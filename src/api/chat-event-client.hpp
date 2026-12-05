#pragma once

#include "api/chat-dto.hpp"
#include "api/chat-target.hpp"
#include "api/sse-parser.hpp"

#include <QNetworkAccessManager>
#include <QNetworkReply>
#include <QPointer>
#include <QTimer>

namespace gost::api {

/** Ведёт один ограниченный HTTP-поток Chat SSE в GUI-потоке.
 * Контроллер решает, когда подписаться снова и какой подтверждённый cursor использовать.
 * Обработчики могут отозвать подписку из вызова, поэтому каждый её оборот проверяет поколение.
 */
class ChatEventClient final : public QObject {
public:
	// OpenHandler подтверждает только получение заголовков SSE.
	using OpenHandler = std::function<void()>;
	// EventHandler получает одно проверенное событие и передаёт его в модель.
	using EventHandler = std::function<void(ChatEvent)>;
	// ErrorHandler получает причину завершения; Decode или Limit означают необходимость нового снимка.
	using ErrorHandler = std::function<void(Error)>;

	/** Создаёт отдельный менеджер SSE без системного прокси. */
	explicit ChatEventClient(QObject *parent = nullptr);
	/** Отзывает собственную подписку до уничтожения менеджера. */
	~ChatEventClient() override;
	/** Открывает только указанную ленту с непрозрачным курсором снимка или применённого события. */
	void subscribe(const ChatTarget &target, const QString &cursor, OpenHandler onOpen, EventHandler onEvent,
		       ErrorHandler onError);
	/** Отменяет HTTP-ответ и ожидающие продолжения без уведомления об ошибке. */
	void close() noexcept;

private:
	/** Проверяет начальный статус и MIME и один раз сообщает принятие заголовков. */
	bool acceptHeaders();
	/** Читает одну ограниченную порцию и обрабатывает часть готовых кадров либо наблюдает EOF. */
	void drain();
	/** Ставит одно продолжение чтения для актуального поколения HTTP-ответа. */
	void scheduleDrain();
	/** Завершает текущую подписку до доставки ошибки контроллеру. */
	void fail(ErrorKind kind, int status = 0);

	// network_ обслуживает Chat SSE отдельно от REST и медиа; владеет ответами Qt.
	QNetworkAccessManager network_;
	// reply_ обозначает единственный активный ответ, пока он относится к открытому поколению.
	QPointer<QNetworkReply> reply_;
	// watchdog_ применяет сначала срок ожидания заголовков, затем срок между порциями SSE.
	QTimer watchdog_;
	// parser_ держит только незавершённый кадр и ограниченную очередь полных кадров.
	SSEParser parser_;
	// onOpen_ сообщает о подтверждённом формате SSE независимо от состояния чата.
	OpenHandler onOpen_;
	// onEvent_ передаёт в контроллер уже проверенный кадр.
	EventHandler onEvent_;
	// onError_ уведомляет контроллер об окончании логической подписки.
	ErrorHandler onError_;
	// serial_ отсекает отложенные чтения прежнего ответа даже после немедленной новой подписки.
	quint64 serial_ = 0;
	// opened_ отделяет ожидание заголовков от чтения байтов с известным типом.
	bool opened_ = false;
	// finished_ сообщает EOF транспорта; буфер ответа может ещё содержать байты.
	bool finished_ = false;
	// scheduled_ разрешает не более одного отложенного чтения этого ответа.
	bool scheduled_ = false;
};

} // namespace gost::api
