#pragma once

#include "api/api-client.hpp"
#include "api/chat-dto.hpp"
#include "api/chat-event-client.hpp"
#include "api/chat-target.hpp"

#include <QObject>
#include <QTimer>
#include <optional>
#include <memory>
#include <thread>

namespace gost {

/** Согласует снимок, отдельную SSE-подписку и явные действия пользователя над одной лентой.
 * Контроллер и модель принадлежат GUI-потоку. Большой JSON снимка разбирается одной фоновой задачей,
 * которая не обращается к GUI. Поколение контекста защищает REST и SSE от смены профиля или цели.
 * Отдельное поколение чтения отзывает старый снимок и кадры при resync и подтверждённой очистке.
 */
class ChatFeedController final : public QObject {
	Q_OBJECT

public:
	/** Создаёт независимую подсистему чата без выбранного профиля и сетевой цели. */
	explicit ChatFeedController(QObject *parent = nullptr);
	/** Отменяет сеть и синхронно дожидается выхода фонового разбора. */
	~ChatFeedController() override;
	/** Применяет подтверждённый профиль и цель. Повтор той же пары сохраняет её подписку. */
	void configure(QString profileUuid, std::optional<api::ChatTarget> target);
	/** Явно запрашивает новый снимок текущей цели, в том числе после постоянного отказа. */
	void reconnect();
	/** Настраивает общий срок новых REST-запросов; ожидание кадров SSE имеет отдельные сроки. */
	void setHttpTimeoutSeconds(int seconds);
	/** Необратимо отзывает сеть и модель, отменяет и присоединяет разбор без цикла GUI. */
	void shutdown() noexcept;
	/** Отправляет запуск генератора на применённый сервер с интервалом 1000 мс. */
	void startTest();
	/** Просит остановить генератор без удаления поступивших сообщений. */
	void stopTest();
	/** Просит очистить общую ленту даже при отсутствии Session или видимых сообщений. */
	void clear();

	/** Возвращает текущий ограниченный хвост в порядке получения сервером. */
	const std::deque<api::ChatMessage> &messages() const noexcept { return history_.messages; }
	/** Возвращает наблюдавшиеся оперативные статусы источников выбранного потока. */
	const std::vector<api::ChatSourceStatus> &sourceStatuses() const noexcept { return statuses_; }
	/** Возвращает отдельно последний маркер наблюдавшейся потери сообщений. */
	const std::optional<api::ChatGap> &gap() const noexcept { return gap_; }
	/** Возвращает доверенный ключ локализации текущего сетевого состояния. */
	const char *connectionStatusKey() const noexcept { return connectionStatus_; }
	/** Возвращает доверенный ключ последнего действия или пустую строку. */
	const char *operationStatusKey() const noexcept { return operationStatus_; }
	/** Показывает, что транспорт ещё наблюдает результат одного явного действия. */
	bool operationPending() const noexcept { return operationPending_; }
	/** Показывает наличие применённой цели в подтверждённом профиле. */
	bool hasTarget() const noexcept { return target_.has_value(); }
	/** Показывает наличие реальной Session в последнем принятом снимке. */
	bool hasLiveSession() const noexcept { return !sessionId_.isEmpty(); }

signals:
	/** Сообщает об изменении соединения, явного действия, статусов источников или потерь. */
	void stateChanged();
	/** Сообщает об изменениях ленты; обычные сообщения могут доставляться пакетом. */
	void messagesChanged();

private:
	// SnapshotTask удерживает один результат до его чтения в GUI или синхронной остановки.
	struct SnapshotTask;
	/** Отзывает HTTP-чтение, подписку и предстоящую повторную попытку, сохраняя явный POST. */
	void invalidateRead() noexcept;
	/** Планирует свежий снимок; немедленный запуск ожидает освобождения прежней фоновой задачи. */
	void requestSnapshot(bool delayed = false, bool withdrewFeed = false);
	/** Запускает GET после завершения предыдущего разбора и наступления срока повтора. */
	void beginSnapshot();
	/** Передаёт сырое тело единственной фоновой задаче с идентификатором исходной попытки. */
	void decodeSnapshot(QByteArray body);
	/** Забирает готовый результат и присоединяет закончившийся поток. */
	void finishSnapshot();
	/** Заменяет модель одним проверенным срезом и открывает подписку с его курсора. */
	void commitSnapshot(api::ChatSnapshot snapshot);
	/** Открывает Chat SSE с последней подтверждённой позиции актуального чтения. */
	void subscribe();
	/** Применяет один кадр и только затем продвигает курсор. */
	void applyEvent(api::ChatEvent event);
	/** Выбирает повтор текущей позиции, новый снимок либо прекращение восстановления после отказа. */
	void readFailed(const api::Error &error, bool fromSse);
	/** Выдерживает растущую ограниченную паузу с разбросом между попытками. */
	void armRetry();
	/** Передаёт одно действие с текущим адресом и фиксирует его результат только в этом контексте. */
	void send(api::ChatMutation action);
	/** Удаляет проекцию отозванной эпохи, её sequence watermark и подтверждённый cursor. */
	void withdrawFeed() noexcept;
	/** Публикует изменения состояний и при необходимости немедленное изменение ленты. */
	void publish(bool messages = false);

	// rest_ обслуживает Chat GET и независимый POST без участия клиента медиаопераций.
	api::APIClient rest_;
	// events_ владеет отдельным HTTP-ответом Chat SSE.
	api::ChatEventClient events_;
	// reader_ идентифицирует отменяемые GET отдельно от POST с receiver=this.
	QObject reader_;
	// retryTimer_ хранит срок следующего чтения без очереди будущих запросов.
	QTimer retryTimer_;
	// workerTimer_ периодически проверяет единственный результат без межпоточных callbacks.
	QTimer workerTimer_;
	// messagesTimer_ собирает обычные добавления в одно уведомление GUI.
	QTimer messagesTimer_;
	// workerTask_ удерживает состояние текущего разбора до присоединения потока.
	std::unique_ptr<SnapshotTask> workerTask_;
	// worker_ принадлежит только GUI; при EXIT отменяется и присоединяется напрямую.
	std::jthread worker_;

	// profileUuid_ связывает ленту с подтверждённым постоянным ID профиля OBS.
	QString profileUuid_;
	// target_ хранит только применённую ссылку, независимо от редактируемого поля.
	std::optional<api::ChatTarget> target_;
	// context_ отсекает результаты чтения и явных действий прежнего адреса или профиля.
	quint64 context_ = 0;
	// read_ дополнительно отзывает результаты чтения в неизменном контексте.
	quint64 read_ = 0;
	// wantedSnapshot_ обозначает единственный заменяемый запрос нового снимка.
	bool wantedSnapshot_ = false;
	// retryStep_ регулирует задержку обычного восстановления и повторного чтения снимка.
	int retryStep_ = 0;
	// badSseCount_ ограничивает число последовательных попыток при несовместимых кадрах, MIME или курсоре.
	int badSseCount_ = 0;
	// stopped_ навсегда запрещает запросы после завершения Runtime.
	bool stopped_ = false;

	// cursor_ продвигается только по атомарно принятому снимку или успешно применённому кадру.
	QString cursor_;
	// sessionId_ хранит подтверждённую реальную Session; пустая строка обозначает предсессионное состояние.
	QString sessionId_;
	// history_ удерживает только строки текущей эпохи и её верхнюю границу seq.
	api::ChatHistory history_;
	// statuses_ хранит последнее подтверждённое состояние по каждому источнику.
	std::vector<api::ChatSourceStatus> statuses_;
	// gap_ содержит последнее наблюдение потерь отдельно от сообщений.
	std::optional<api::ChatGap> gap_;
	// connectionStatus_ хранит статический ключ локализации соединения.
	const char *connectionStatus_ = "Chat.Connection.Idle";
	// operationStatus_ хранит статический ключ локализации наблюдавшегося результата команды.
	const char *operationStatus_ = "";
	// operationPending_ ограничивает явные действия одним запросом за раз без очереди.
	bool operationPending_ = false;
};

} // namespace gost
