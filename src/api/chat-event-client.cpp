#include "api/chat-event-client.hpp"
#include "api/json-decoder.hpp"

#include <QNetworkProxy>
#include <QNetworkRequest>
#include <QUrlQuery>
#include <utility>

namespace gost::api {
namespace {
// Ограничивает время установления HTTP-ответа отдельно от срока простоя SSE.
constexpr int handshakeMs = 15000;
// Сервер присылает heartbeat в режиме ожидания; эта пауза допускает несколько пропусков heartbeat.
constexpr int idleMs = 45000;
// Ограничивает число байтов, переданных парсеру за один оборот Qt.
constexpr qsizetype readBytes = 4 * 1024;
// Ограничивает сетевой буфер Qt; полные кадры хранятся отдельно в SSEParser.
constexpr qsizetype replyBufferBytes = 64 * 1024;
// Ограничивает число применений событий за один оборот Qt при плотном replay.
constexpr int framesPerTurn = 16;

/** Готовит пределы парсера Chat SSE независимо от пределов существующего EventClient. */
Limits parserLimits()
{
	// limits ограничивает полный кадр и очередь, возникшую при обработке конечной порции входа.
	Limits limits;
	limits.frameBytes = chatFrameBytes;
	limits.pendingBytes = chatFrameBytes + readBytes;
	limits.pendingEvents = 256;
	return limits;
}
} // namespace

ChatEventClient::ChatEventClient(QObject *parent)
	: QObject(parent),
	  network_(this),
	  watchdog_(this),
	  parser_(parserLimits(), SSEParser::ByteCount::Physical)
{
	network_.setProxy(QNetworkProxy(QNetworkProxy::NoProxy));
	watchdog_.setSingleShot(true);
	// Таймер отвечает только за установленный в данный момент ответ.
	connect(&watchdog_, &QTimer::timeout, this, [this] { fail(ErrorKind::Timeout); });
}

ChatEventClient::~ChatEventClient()
{
	close();
}

void ChatEventClient::subscribe(const ChatTarget &target, const QString &cursor, OpenHandler onOpen,
				EventHandler onEvent, ErrorHandler onError)
{
	close();
	onOpen_ = std::move(onOpen);
	onEvent_ = std::move(onEvent);
	onError_ = std::move(onError);
	if (!validChatCursor(cursor)) {
		fail(ErrorKind::Contract);
		return;
	}

	// url строится только из подтверждённого origin и API-маршрута точного Stream.
	auto url = target.origin();
	url.setPath(QStringLiteral("/api/v1") + ChatTarget::apiPath(target.streamId(), QLatin1String("events")),
		    QUrl::StrictMode);
	// query передаёт курсор как одно значение, включая зарезервированные символы внутри него.
	QUrlQuery query;
	query.addQueryItem(QStringLiteral("cursor"), QString::fromLatin1(QUrl::toPercentEncoding(cursor)));
	url.setQuery(query);
	// request запрещает переадресацию и оставляет штатную проверку сертификатов Qt.
	QNetworkRequest request(url);
	request.setAttribute(QNetworkRequest::RedirectPolicyAttribute, QNetworkRequest::ManualRedirectPolicy);
	request.setRawHeader("Accept", "text/event-stream");

	reply_ = network_.get(request);
	reply_->setReadBufferSize(replyBufferBytes);
	watchdog_.start(handshakeMs);
	// Изменение метаданных позволяет принять 200 даже до первой полезной строки.
	connect(reply_, &QNetworkReply::metaDataChanged, this, [this] { drain(); });
	// Новые байты либо EOF будят единственный ограниченный конвейер.
	connect(reply_, &QNetworkReply::readyRead, this, [this] { drain(); });
	connect(reply_, &QNetworkReply::finished, this, [this] {
		finished_ = true;
		drain();
	});
}

void ChatEventClient::close() noexcept
{
	++serial_;
	watchdog_.stop();
	scheduled_ = false;
	opened_ = false;
	finished_ = false;
	parser_.reset();
	onOpen_ = {};
	onEvent_ = {};
	onError_ = {};
	// reply заимствуется до deleteLater; отсоединение сигналов предшествует синхронному abort.
	if (auto *reply = reply_.data()) {
		reply_ = nullptr;
		disconnect(reply, nullptr, this, nullptr);
		reply->abort();
		reply->deleteLater();
	}
}

bool ChatEventClient::acceptHeaders()
{
	if (opened_)
		return true;
	// status равен нулю, пока транспорт не получил HTTP-ответ с заголовками.
	const int status = reply_->attribute(QNetworkRequest::HttpStatusCodeAttribute).toInt();
	if (status == 0) {
		if (finished_)
			fail(reply_->error() == QNetworkReply::SslHandshakeFailedError ? ErrorKind::Tls
										       : ErrorKind::Transport);
		return false;
	}
	if (status != 200) {
		fail(ErrorKind::Http, status);
		return false;
	}
	// mime выделяет часть Content-Type до необязательных параметров.
	const auto mime = reply_->header(QNetworkRequest::ContentTypeHeader)
				  .toString()
				  .section(QLatin1Char(';'), 0, 0)
				  .trimmed()
				  .toLower();
	if (mime != QLatin1String("text/event-stream")) {
		fail(ErrorKind::Contract, status);
		return false;
	}
	opened_ = true;
	watchdog_.start(idleMs);
	// serial отличает отозванный ответ, guard защищает удаление клиента, callback живёт до конца вызова.
	const auto serial = serial_;
	const QPointer<ChatEventClient> guard(this);
	const auto callback = onOpen_;
	if (callback)
		callback();
	return guard && serial == serial_;
}

void ChatEventClient::drain()
{
	if (!reply_ || scheduled_ || !acceptHeaders())
		return;

	if (!parser_.hasFrame() && !parser_.hasError() && reply_->bytesAvailable() > 0) {
		// bytes ограничивает работу с входным буфером; даже служебные комментарии продлевают срок простоя.
		const auto bytes = reply_->read(readBytes);
		if (!bytes.isEmpty()) {
			watchdog_.start(idleMs);
			parser_.feed(bytes);
		}
	}
	if (finished_ && reply_->bytesAvailable() == 0)
		parser_.finish();
	// delivered считает уже обработанные события этого оборота.
	for (int delivered = 0; delivered < framesPerTurn && parser_.hasFrame(); ++delivered) {
		// event содержит один декодированный кадр; ошибка ведёт к новому снимку.
		auto event = decodeChatEvent(parser_.takeFrame());
		if (!event) {
			fail(ErrorKind::Decode);
			return;
		}
		// serial и guard защищают от смены подписки или удаления клиента в обработчике.
		const auto serial = serial_;
		const QPointer<ChatEventClient> guard(this);
		// callback сохраняется локально, так как событие resync может немедленно закрыть подписку.
		const auto callback = onEvent_;
		if (callback)
			callback(std::move(*event));
		if (!guard || serial != serial_)
			return;
	}

	if (parser_.hasFrame()) {
		scheduleDrain();
		return;
	}
	if (parser_.hasError()) {
		fail(parser_.error().kind);
		return;
	}
	if (reply_->bytesAvailable() > 0) {
		scheduleDrain();
		return;
	}
	if (finished_) {
		// EOF не завершает частичную строку или кадр. Контроллер возобновляет с последнего применённого cursor.
		fail(reply_->error() == QNetworkReply::SslHandshakeFailedError ? ErrorKind::Tls : ErrorKind::Transport);
	}
}

void ChatEventClient::scheduleDrain()
{
	if (scheduled_)
		return;
	scheduled_ = true;
	// serial связывает продолжение с конкретным HTTP-ответом.
	const auto serial = serial_;
	// Обработчик снимает флаг только своего поколения и продолжает читать его очередь кадров.
	QTimer::singleShot(0, this, [this, serial] {
		if (serial != serial_)
			return;
		scheduled_ = false;
		drain();
	});
}

void ChatEventClient::fail(ErrorKind kind, int status)
{
	// callback извлекается до close, поскольку закрытие очищает обработчики поколения.
	auto callback = std::move(onError_);
	close();
	if (callback)
		callback(makeError(kind, status));
}

} // namespace gost::api
