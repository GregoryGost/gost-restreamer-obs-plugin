#include "core/chat-feed-controller.hpp"
#include "api/json-decoder.hpp"

#include <QPointer>
#include <QRandomGenerator>
#include <algorithm>
#include <atomic>
#include <utility>

namespace gost {
namespace {
using api::ChatEvent;
using api::ChatMutation;
using api::ErrorKind;

/** Задаёт отдельные слоты чтения и явного действия у общего Chat REST-клиента. */
api::Limits chatRestLimits()
{
	// limits оставляет ровно два активных запроса без очереди и ограничивает порцию чтения GUI.
	api::Limits limits;
	limits.maxActiveRequests = 2;
	limits.maxQueuedRequests = 0;
	limits.readBytes = 64 * 1024;
	return limits;
}

/** Определяет временные отказы сети и временные HTTP-отказы с доверием к известному статусу. */
bool transientReadFailure(const api::Error &error)
{
	return error.kind == ErrorKind::Timeout || error.kind == ErrorKind::Transport ||
	       (error.kind == ErrorKind::Http &&
		(error.httpStatus == 408 || error.httpStatus == 429 || error.httpStatus >= 500));
}
} // namespace

/** Передаёт результат из рабочего потока в GUI после release/acquire done. */
struct ChatFeedController::SnapshotTask {
	// context и read фиксируют поколения профиля/цели и исходного HTTP-чтения.
	quint64 context = 0;
	quint64 read = 0;
	// snapshot записывается только рабочим потоком; GUI читает после done и join.
	std::optional<api::ChatSnapshot> snapshot;
	// done сообщает, что результат полностью записан и поток заканчивает свою функцию.
	std::atomic_bool done = false;
};

/** Подключает три ограниченных продолжения GUI для повтора, разбора и доставки сообщений. */
ChatFeedController::ChatFeedController(QObject *parent)
	: QObject(parent),
	  rest_(chatRestLimits(), this),
	  events_(this),
	  reader_(this),
	  retryTimer_(this),
	  workerTimer_(this),
	  messagesTimer_(this)
{
	retryTimer_.setSingleShot(true);
	// Таймер читает один новый снимок либо открывает одну подписку с последней позиции.
	connect(&retryTimer_, &QTimer::timeout, this, [this] {
		if (!target_ || stopped_)
			return;
		connectionStatus_ = "Chat.Connection.Connecting";
		if (wantedSnapshot_)
			beginSnapshot();
		else
			subscribe();
		publish();
	});

	workerTimer_.setInterval(15);
	// Таймер опрашивает только малый флаг, а результат переносится после завершения разбора.
	connect(&workerTimer_, &QTimer::timeout, this, [this] { finishSnapshot(); });

	messagesTimer_.setSingleShot(true);
	messagesTimer_.setInterval(25);
	// Таймер объединяет обновления ленты, пока GUI успевает обработать новые сетевые кадры.
	connect(&messagesTimer_, &QTimer::timeout, this, [this] { emit messagesChanged(); });
}

ChatFeedController::~ChatFeedController()
{
	shutdown();
}

void ChatFeedController::configure(QString profileUuid, std::optional<api::ChatTarget> target)
{
	if (stopped_)
		return;
	if (profileUuid.isEmpty())
		target.reset();
	if (profileUuid_ == profileUuid && target_ == target) {
		target_ = std::move(target);
		return;
	}

	++context_;
	invalidateRead();
	profileUuid_ = std::move(profileUuid);
	target_ = std::move(target);
	rest_.configure(target_ ? target_->origin() : QUrl{}, {context_, 0});
	operationPending_ = false;
	operationStatus_ = "";
	retryStep_ = 0;
	badSseCount_ = 0;
	withdrawFeed();
	if (target_) {
		requestSnapshot(false, true);
		return;
	}
	connectionStatus_ = "Chat.Connection.Idle";
	publish(true);
}

void ChatFeedController::reconnect()
{
	if (stopped_ || !target_)
		return;
	retryStep_ = 0;
	badSseCount_ = 0;
	requestSnapshot();
}

void ChatFeedController::setHttpTimeoutSeconds(int seconds)
{
	rest_.setHttpTimeoutMs(std::clamp(seconds, 5, 60) * 1000);
}

void ChatFeedController::shutdown() noexcept
{
	if (stopped_)
		return;
	stopped_ = true;
	++context_;
	invalidateRead();
	rest_.shutdown();
	workerTimer_.stop();
	if (worker_.joinable())
		worker_.join();
	workerTask_.reset();
	target_.reset();
	profileUuid_.clear();
	withdrawFeed();
	operationPending_ = false;
	operationStatus_ = "";
	connectionStatus_ = "Chat.Connection.Idle";
}

void ChatFeedController::startTest()
{
	send(ChatMutation::StartTest);
}

void ChatFeedController::stopTest()
{
	send(ChatMutation::StopTest);
}

void ChatFeedController::clear()
{
	send(ChatMutation::Clear);
}

void ChatFeedController::invalidateRead() noexcept
{
	++read_;
	rest_.cancelRequests(&reader_);
	events_.close();
	retryTimer_.stop();
	if (worker_.joinable())
		worker_.request_stop();
	wantedSnapshot_ = false;
}

void ChatFeedController::requestSnapshot(bool delayed, bool withdrewFeed)
{
	invalidateRead();
	wantedSnapshot_ = true;
	connectionStatus_ = delayed ? "Chat.Connection.Retrying" : "Chat.Connection.Connecting";
	if (delayed)
		armRetry();
	else
		beginSnapshot();
	publish(withdrewFeed);
}

void ChatFeedController::beginSnapshot()
{
	if (stopped_ || !target_ || !wantedSnapshot_ || workerTask_ || retryTimer_.isActive())
		return;
	wantedSnapshot_ = false;
	// attempt закрепляет один GET за попыткой даже при том же профиле и адресе.
	const auto attempt = read_;
	rest_.getChatSnapshot(target_->streamId(), &reader_,
			      // Обработчик либо передаёт ограниченное тело разбору, либо обновляет состояние чтения.
			      [this, attempt](api::RequestContext context, api::Result<QByteArray> result) {
				      if (stopped_ || context.connection != context_ || attempt != read_)
					      return;
				      if (result)
					      decodeSnapshot(std::move(*result.value));
				      else
					      readFailed(*result.error, false);
			      });
}

void ChatFeedController::decodeSnapshot(QByteArray body)
{
	workerTask_ = std::make_unique<SnapshotTask>();
	workerTask_->context = context_;
	workerTask_->read = read_;
	// task заимствуется потоком только до join; streamId фиксирует ожидаемого владельца снимка.
	auto *task = workerTask_.get();
	const auto streamId = target_->streamId();

	try {
		// Поток держит одно сырое тело и публикует только проверенную проекцию, не вызывая GUI.
		worker_ = std::jthread([task, streamId, body = std::move(body)](std::stop_token stop) mutable {
			try {
				task->snapshot = api::decodeChatSnapshot(body, streamId, stop);
			} catch (...) {
				// Ошибка разбора или выделения памяти не частично заменяет модель.
				task->snapshot.reset();
			}
			body.clear();
			task->done.store(true, std::memory_order_release);
		});
	} catch (...) {
		workerTask_.reset();
		readFailed(api::makeError(ErrorKind::Transport), false);
		return;
	}
	workerTimer_.start();
}

void ChatFeedController::finishSnapshot()
{
	if (!workerTask_ || !workerTask_->done.load(std::memory_order_acquire))
		return;

	workerTimer_.stop();
	worker_.join();
	// completed владеет единственным результатом и освобождает слот для отложенного чтения.
	auto completed = std::move(workerTask_);
	if (stopped_ || completed->context != context_ || completed->read != read_) {
		beginSnapshot();
		return;
	}
	if (!completed->snapshot) {
		readFailed(api::makeError(ErrorKind::Decode), false);
		return;
	}
	commitSnapshot(std::move(*completed->snapshot));
}

void ChatFeedController::commitSnapshot(api::ChatSnapshot snapshot)
{
	// samePosition подтверждает прежнюю позицию. Новый cursor из снимка может принадлежать другой
	// серверной ленте даже при неизменном session_id. SSE продолжит чтение от этой позиции.
	const bool samePosition = !cursor_.isEmpty() && snapshot.cursor == cursor_ && snapshot.sessionId == sessionId_;
	if (samePosition)
		snapshot.history.watermark = std::max(snapshot.history.watermark, history_.watermark);
	else
		gap_.reset();

	sessionId_ = std::move(snapshot.sessionId);
	cursor_ = std::move(snapshot.cursor);
	history_ = std::move(snapshot.history);
	statuses_ = std::move(snapshot.statuses);
	subscribe();
	publish(true);
}

void ChatFeedController::subscribe()
{
	// attempt и context сохраняют точную read-границу для всех обработчиков отдельного SSE-ответа.
	const auto attempt = read_;
	const auto context = context_;
	events_.subscribe(
		*target_, cursor_,
		// Полученные заголовки подтверждают доступность транспорта, даже если подписка ожидает Session.
		[this, attempt, context] {
			if (!stopped_ && context == context_ && attempt == read_) {
				connectionStatus_ = "Chat.Connection.Connected";
				publish();
			}
		},
		// Применение кадра разрешено только пока сохраняется исходная граница чтения.
		[this, attempt, context](ChatEvent event) {
			if (!stopped_ && context == context_ && attempt == read_)
				applyEvent(std::move(event));
		},
		// Отказ отозванной подписки не планирует очередное чтение поверх нового контекста.
		[this, attempt, context](api::Error error) {
			if (!stopped_ && context == context_ && attempt == read_)
				readFailed(error, true);
		});
}

void ChatFeedController::applyEvent(ChatEvent event)
{
	if (event.kind == ChatEvent::Kind::Resync) {
		// withdrew отзывает старую ленту при переходе в ожидание или к другой Session.
		// При том же живом session_id resync может означать удаление статуса источника.
		const bool withdrew = sessionId_.isEmpty() || event.sessionId != sessionId_;
		if (withdrew)
			withdrawFeed();
		// delayed включает backoff после первой явной пересинхронизации, не откладывая первый снимок.
		const bool delayed = retryStep_ != 0;
		if (!delayed)
			retryStep_ = 1;
		requestSnapshot(delayed, withdrew);
		return;
	}
	if (event.sessionId != sessionId_) {
		readFailed(api::makeError(ErrorKind::Contract), true);
		return;
	}
	if (event.kind == ChatEvent::Kind::SessionClosed) {
		withdrawFeed();
		retryStep_ = 0;
		requestSnapshot(false, true);
		return;
	}
	if (event.cursor == cursor_)
		return;

	// messagesImmediate сообщает синхронное очищение истории. state обновляет только отдельную модель наблюдений.
	bool messagesImmediate = false;
	bool state = false;
	switch (event.kind) {
	case ChatEvent::Kind::Message:
		if (history_.append(std::move(*event.message)) && !messagesTimer_.isActive())
			messagesTimer_.start();
		break;
	case ChatEvent::Kind::SourceStatus: {
		// current указывает на прежний оперативный статус того же источника, если он известен.
		const auto current = std::find_if(statuses_.begin(), statuses_.end(), [&event](const auto &status) {
			return status.sourceId == event.status->sourceId;
		});
		if (current != statuses_.end())
			*current = std::move(*event.status);
		else if (statuses_.size() < api::chatStatusEntries)
			statuses_.push_back(std::move(*event.status));
		else {
			readFailed(api::makeError(ErrorKind::Limit), true);
			return;
		}
		state = true;
		break;
	}
	case ChatEvent::Kind::Gap:
		gap_ = std::move(event.gap);
		state = true;
		break;
	case ChatEvent::Kind::Cleared:
		history_.clear();
		messagesImmediate = true;
		break;
	case ChatEvent::Kind::Resync:
	case ChatEvent::Kind::SessionClosed:
		break;
	}
	cursor_ = std::move(event.cursor);
	retryStep_ = 0;
	badSseCount_ = 0;
	if (state || messagesImmediate)
		publish(messagesImmediate);
}

void ChatFeedController::readFailed(const api::Error &error, bool fromSse)
{
	// needsSnapshot отличает потерю доказуемой последовательности SSE от обычного обрыва транспорта.
	const bool needsSnapshot =
		fromSse && (error.kind == ErrorKind::Contract || error.kind == ErrorKind::Decode ||
			    error.kind == ErrorKind::Limit ||
			    (error.kind == ErrorKind::Http && (error.httpStatus == 400 || error.httpStatus == 409)));
	if (needsSnapshot && ++badSseCount_ <= 3) {
		requestSnapshot(true);
		return;
	}
	if (transientReadFailure(error)) {
		if (!fromSse) {
			requestSnapshot(true);
			return;
		}
		invalidateRead();
		armRetry();
		connectionStatus_ = "Chat.Connection.Retrying";
	} else {
		invalidateRead();
		if (error.kind == ErrorKind::Tls)
			connectionStatus_ = "Chat.Connection.TlsError";
		else if (error.kind == ErrorKind::Http && error.httpStatus == 204)
			connectionStatus_ = "Chat.Connection.Unavailable";
		else if (error.kind == ErrorKind::Http && !needsSnapshot)
			connectionStatus_ = "Chat.Connection.HttpError";
		else
			connectionStatus_ = "Chat.Connection.Incompatible";
	}
	publish();
}

void ChatFeedController::armRetry()
{
	// step и delay задают удвоение паузы до предела, jitter рассеивает одновременные переподключения.
	const int step = std::min(retryStep_, 6);
	const int delay = std::min(500 << step, 24000);
	const int jitter = QRandomGenerator::global()->bounded(delay / 4 + 1);
	retryStep_ = std::min(retryStep_ + 1, 6);
	retryTimer_.start(delay + jitter);
}

void ChatFeedController::send(ChatMutation action)
{
	if (stopped_ || !target_ || operationPending_)
		return;
	operationPending_ = true;
	operationStatus_ = "Chat.Operation.Pending";
	rest_.postChat(
		target_->streamId(), action, this,
		// Результат команды обновляет свой статус; Clear сверяет историю только через новый GET после ACK.
		[this, action](api::RequestContext context, api::Result<api::Empty> result) {
			if (stopped_ || context.connection != context_)
				return;
			operationPending_ = false;
			if (result) {
				switch (action) {
				case ChatMutation::StartTest:
					operationStatus_ = "Chat.Operation.TestStarted";
					break;
				case ChatMutation::StopTest:
					operationStatus_ = "Chat.Operation.TestStopped";
					break;
				case ChatMutation::Clear:
					operationStatus_ = "Chat.Operation.Cleared";
					requestSnapshot();
					return;
				}
			} else {
				// error различает явное HTTP-отклонение и отказ без достоверного результата записи.
				const auto &error = *result.error;
				// rejected подтверждает, что сервер ответил 4xx, кроме решения после истечения срока.
				const bool rejected = error.kind == ErrorKind::Http && error.httpStatus >= 400 &&
						      error.httpStatus < 500 && error.httpStatus != 408;
				if (action == ChatMutation::StartTest && rejected && error.httpStatus == 409) {
					operationStatus_ = "Chat.Operation.TestUnavailable";
				} else if (!error.requestSent || rejected) {
					operationStatus_ = "Chat.Operation.Rejected";
				} else {
					operationStatus_ = "Chat.Operation.Unknown";
					if (action == ChatMutation::Clear) {
						requestSnapshot();
						return;
					}
				}
			}
			publish();
		});
	publish();
}

void ChatFeedController::withdrawFeed() noexcept
{
	messagesTimer_.stop();
	history_.clear();
	history_.watermark = 0;
	statuses_.clear();
	gap_.reset();
	sessionId_.clear();
	cursor_.clear();
}

void ChatFeedController::publish(bool messages)
{
	if (!messages) {
		emit stateChanged();
		return;
	}
	messagesTimer_.stop();
	// guard и context защищают второе уведомление, если потребитель ленты уже сменил контекст или удалил контроллер.
	const QPointer<ChatFeedController> guard(this);
	const auto context = context_;
	emit messagesChanged();
	if (guard && !stopped_ && context == context_)
		emit stateChanged();
}

} // namespace gost
