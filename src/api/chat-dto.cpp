#include "api/chat-dto.hpp"
#include "api/sse-parser.hpp"

#include <QSet>
#include <algorithm>
#include <initializer_list>
#include <utility>

namespace gost::api {
namespace {
/** Заимствует поле объекта или возвращает единое отсутствующее значение без копирования дерева. */
const JsonValue &field(const JsonValue &object, QLatin1StringView key)
{
	// missing используется для отсутствующих полей, в том числе у значения другого типа.
	static const JsonValue missing;
	// values заимствует набор полей, it обозначает точное совпадение имени.
	const auto &values = object.toObject();
	const auto it = values.constFind(QString(key));
	return it == values.cend() ? missing : it.value();
}

/** Читает обязательную строку, оставляя проверку её значения вызывающей стороне. */
bool stringField(const JsonValue &object, QLatin1StringView key, QString &out)
{
	// value удерживает ссылку на исходное типизированное поле.
	const auto &value = field(object, key);
	if (!value.isString())
		return false;
	out = value.toString();
	return true;
}

/** Читает необязательную строку; явно переданный JSON null не заменяет отсутствие поля. */
bool optionalString(const JsonValue &object, QLatin1StringView key, QString &out)
{
	// value различает отсутствие, валидную строку и значение чужого типа.
	const auto &value = field(object, key);
	if (value.isUndefined())
		return true;
	return stringField(object, key, out);
}

/** Проверяет ровно одно из допустимых контрактом ASCII-значений, включая заданную явно пустую строку. */
bool oneOf(const QString &value, std::initializer_list<QLatin1StringView> allowed)
{
	return std::find(allowed.begin(), allowed.end(), value) != allowed.end();
}

/** Допускает площадки, предусмотренные данным контрактом Chat API. */
bool platform(const QString &value)
{
	return oneOf(value, {QLatin1String("youtube"), QLatin1String("twitch"), QLatin1String("vk_video_live")});
}

/** Проверяет закрытый список причин, общих для состояний и кадров. */
bool validReason(const QString &reason)
{
	return oneOf(reason,
		     {QLatin1String(""), QLatin1String("no_broadcast"), QLatin1String("selection_required"),
		      QLatin1String("chat_unavailable"), QLatin1String("chat_ended"), QLatin1String("chat_disabled"),
		      QLatin1String("credentials_required"), QLatin1String("network"), QLatin1String("quota"),
		      QLatin1String("configuration"), QLatin1String("limit"), QLatin1String("upstream_gap")});
}

/** Проверяет принадлежность записи переданной эпохе и извлекает текст без внешних изображений и ссылок. */
std::optional<ChatMessage> messageValue(const JsonValue &value, const QString &sessionId)
{
	// message собирает проектируемые поля только после проверки структуры записи.
	ChatMessage message;
	// author является объектом площадки; клиента интересует только отображаемое имя.
	const auto &author = field(value, QLatin1String("author"));
	if (!value.isObject() || !stringField(value, QLatin1String("session_id"), message.sessionId) ||
	    message.sessionId != sessionId || !stringField(value, QLatin1String("chat_source_id"), message.sourceId) ||
	    !stringField(value, QLatin1String("provider"), message.provider) ||
	    !optionalString(value, QLatin1String("test_provider"), message.testProvider) ||
	    !stringField(value, QLatin1String("text"), message.text) ||
	    !stringField(value, QLatin1String("kind"), message.kind) || !author.isObject() ||
	    !stringField(author, QLatin1String("display_name"), message.author) ||
	    !field(value, QLatin1String("seq")).toUnsigned(message.seq) || message.seq == 0 ||
	    !oneOf(message.kind, {QLatin1String("message"), QLatin1String("supported_system_event")}))
		return std::nullopt;

	if (message.provider == QLatin1String("test")) {
		// channel и providerMessage — обязательные пустые идентификаторы синтетической записи.
		const auto &channel = field(value, QLatin1String("channel_id"));
		const auto &providerMessage = field(value, QLatin1String("provider_message_id"));
		if (!sessionId.isEmpty() || !message.sourceId.isEmpty() || !platform(message.testProvider) ||
		    message.kind != QLatin1String("message") || !channel.isString() || !channel.toString().isEmpty() ||
		    !providerMessage.isString() || !providerMessage.toString().isEmpty())
			return std::nullopt;
	} else if (sessionId.isEmpty() || message.sourceId.isEmpty() || !platform(message.provider) ||
		   !field(value, QLatin1String("test_provider")).isUndefined()) {
		return std::nullopt;
	}
	return message;
}

/** Извлекает подтверждённое состояние источника без переноса его секретной конфигурации. */
std::optional<ChatSourceStatus> statusValue(const JsonValue &value)
{
	// status отдельен от сообщения и ограничен небольшим набором полей.
	ChatSourceStatus status;
	if (!value.isObject() || !stringField(value, QLatin1String("source_id"), status.sourceId) ||
	    status.sourceId.isEmpty() || status.sourceId.size() > 4096 ||
	    !stringField(value, QLatin1String("state"), status.state) ||
	    !oneOf(status.state, {QLatin1String("DISABLED"), QLatin1String("WAITING_OUTPUT"),
				  QLatin1String("DISCOVERING"), QLatin1String("WAITING_CHAT"),
				  QLatin1String("CONNECTING"), QLatin1String("CONNECTED"), QLatin1String("RETRYING"),
				  QLatin1String("AUTH_REQUIRED"), QLatin1String("FAILED"), QLatin1String("STOPPED")}) ||
	    !stringField(value, QLatin1String("reason"), status.reason) || !validReason(status.reason) ||
	    !stringField(value, QLatin1String("changed_at"), status.changedAt) || status.changedAt.isEmpty() ||
	    status.changedAt.size() > 64 || !field(value, QLatin1String("dropped")).toUnsigned(status.dropped))
		return std::nullopt;
	return status;
}

/** Сопоставляет имя на проводе с поддерживаемой операцией над лентой. */
std::optional<ChatEvent::Kind> eventKind(const QString &name)
{
	if (name == QLatin1String("chat.message"))
		return ChatEvent::Kind::Message;
	if (name == QLatin1String("chat.source_status"))
		return ChatEvent::Kind::SourceStatus;
	if (name == QLatin1String("chat.gap"))
		return ChatEvent::Kind::Gap;
	if (name == QLatin1String("chat.cleared"))
		return ChatEvent::Kind::Cleared;
	if (name == QLatin1String("resync_required"))
		return ChatEvent::Kind::Resync;
	if (name == QLatin1String("chat.session_closed"))
		return ChatEvent::Kind::SessionClosed;
	return std::nullopt;
}
} // namespace

qsizetype ChatMessage::retainedBytes() const noexcept
{
	return qsizetype(sizeof(ChatMessage)) +
	       qsizetype(sizeof(QChar)) * (sessionId.size() + sourceId.size() + provider.size() + testProvider.size() +
					   author.size() + text.size() + kind.size());
}

bool ChatHistory::append(ChatMessage message)
{
	if (message.seq <= watermark)
		return false;
	watermark = message.seq;

	// size учитывает только проекцию, которую клиент намерен удерживать после декодирования.
	const auto size = message.retainedBytes();
	if (size > chatHistoryBytes) {
		clear();
		return true;
	}
	messages.push_back(std::move(message));
	bytes += size;
	while (messages.size() > chatHistoryEntries || bytes > chatHistoryBytes) {
		bytes -= messages.front().retainedBytes();
		messages.pop_front();
	}
	return true;
}

void ChatHistory::clear() noexcept
{
	messages.clear();
	bytes = 0;
}

bool validChatCursor(const QString &cursor)
{
	if (cursor.isEmpty() || cursor.size() > 4096 || cursor.toUtf8().size() > 4096)
		return false;
	// ch проверяет запрет сервером управляющих символов, пробелов и запятой в каждом cursor.
	for (const auto ch : cursor)
		if (ch.isSpace() || ch.category() == QChar::Other_Control || ch == QLatin1Char(','))
			return false;
	return true;
}

std::optional<ChatSnapshot> decodeChatSnapshot(const QByteArray &body, const QString &streamId, std::stop_token stop)
{
	// root владеет временным деревом JSON. snapshot удерживает только пригодные для модели значения.
	JsonValue root;
	ChatSnapshot snapshot;
	if (body.size() > chatSnapshotBytes || !parseJson(body, root, stop) || !root.isObject() ||
	    !field(root, QLatin1String("stream_id")).isString() ||
	    field(root, QLatin1String("stream_id")).toString() != streamId ||
	    !stringField(root, QLatin1String("cursor"), snapshot.cursor) || !validChatCursor(snapshot.cursor))
		return std::nullopt;

	// session содержит явный null либо объект идентичности реальной эпохи.
	const auto &session = field(root, QLatin1String("session"));
	if (!session.isNull() &&
	    (!session.isObject() || !stringField(session, QLatin1String("session_id"), snapshot.sessionId) ||
	     snapshot.sessionId.isEmpty()))
		return std::nullopt;

	// messages и statuses — упорядоченные массивы одного среза, а sources содержит неиспользуемую конфигурацию.
	const auto &messages = field(root, QLatin1String("messages"));
	const auto &statuses = field(root, QLatin1String("statuses"));
	if (!messages.isArray() || !statuses.isArray() || !field(root, QLatin1String("sources")).isArray() ||
	    size_t(statuses.toArray().size()) > chatStatusEntries)
		return std::nullopt;
	// ids запрещает несколько оперативных статусов одного источника в полном снимке.
	QSet<QString> ids;
	snapshot.statuses.reserve(size_t(statuses.toArray().size()));
	// item содержит очередной исходный статус, status — его проверенную проекцию.
	for (const auto &item : statuses.toArray()) {
		if (stop.stop_requested())
			return std::nullopt;
		auto status = statusValue(item);
		if (!status || ids.contains(status->sourceId))
			return std::nullopt;
		ids.insert(status->sourceId);
		snapshot.statuses.push_back(std::move(*status));
	}
	// item содержит очередную исходную запись, message — проверенную проекцию с точным seq.
	for (const auto &item : messages.toArray()) {
		if (stop.stop_requested())
			return std::nullopt;
		auto message = messageValue(item, snapshot.sessionId);
		if (!message || !snapshot.history.append(std::move(*message)))
			return std::nullopt;
	}
	return snapshot;
}

std::optional<ChatEvent> decodeChatEvent(const SSEFrame &frame)
{
	// root содержит временный JSON кадра, event собирает проверенные данные для модели.
	JsonValue root;
	ChatEvent event;
	// kind соответствует обязательному имени SSE. reason проверяется и у управляющих кадров.
	QString kind;
	QString reason;
	if (frame.bytes > chatFrameBytes || !parseJson(frame.data, root) || !root.isObject() ||
	    !stringField(root, QLatin1String("kind"), kind) || kind != frame.event ||
	    !stringField(root, QLatin1String("cursor"), event.cursor) || event.cursor != frame.id ||
	    !validChatCursor(event.cursor) || !stringField(root, QLatin1String("reason"), reason) ||
	    !validReason(reason) || !optionalString(root, QLatin1String("session_id"), event.sessionId))
		return std::nullopt;
	// type определяет ожидаемую нагрузку; неизвестное событие требует нового согласованного снимка.
	const auto type = eventKind(kind);
	if (!type)
		return std::nullopt;
	event.kind = *type;

	// message, status и lost должны присутствовать только в предусмотренных протоколом кадрах.
	const auto &message = field(root, QLatin1String("message"));
	const auto &status = field(root, QLatin1String("status"));
	const auto &lost = field(root, QLatin1String("lost"));
	if ((event.kind == ChatEvent::Kind::Message) != !message.isUndefined() ||
	    (event.kind == ChatEvent::Kind::SourceStatus) != !status.isUndefined() ||
	    (event.kind == ChatEvent::Kind::Gap) != !lost.isUndefined())
		return std::nullopt;

	switch (event.kind) {
	case ChatEvent::Kind::Message:
		event.message = messageValue(message, event.sessionId);
		if (!event.message)
			return std::nullopt;
		break;
	case ChatEvent::Kind::SourceStatus:
		event.status = statusValue(status);
		if (!event.status)
			return std::nullopt;
		break;
	case ChatEvent::Kind::Gap:
		event.gap = ChatGap{0, std::move(reason)};
		if (!lost.toUnsigned(event.gap->lost))
			return std::nullopt;
		break;
	case ChatEvent::Kind::Cleared:
	case ChatEvent::Kind::Resync:
	case ChatEvent::Kind::SessionClosed:
		break;
	}
	return event;
}

bool decodeChatTestStarted(const QByteArray &body)
{
	// root содержит только небольшой HTTP-ответ, interval хранит точное целое без округления.
	JsonValue root;
	quint64 interval = 0;
	return body.size() <= chatProblemBytes && parseJson(body, root) && root.isObject() &&
	       field(root, QLatin1String("interval_ms")).toUnsigned(interval) && interval >= 100 && interval <= 60000;
}
} // namespace gost::api
