#pragma once

#include <QByteArray>
#include <QtGlobal>

namespace chat_fixture {

// Возвращает сообщение генератора с точным десятичным seq и публичной меткой Twitch.
// text — синтетическая реплика без кавычек, обратной косой черты и управляющих символов.
inline QByteArray testMessage(quint64 seq, const QByteArray &text)
{
	return R"({"session_id":"","chat_source_id":"","seq":)" + QByteArray::number(seq) +
	       R"(,"provider":"test","test_provider":"twitch","channel_id":"","provider_message_id":"")"
	       R"(,"received_at":"2026-10-25T10:00:00Z","author":{"id":"","display_name":"Автор <теста>"},)"
	       R"("text":")" +
	       text + R"(","parts":[],"badges":[],"kind":"message"})";
}

// Возвращает сообщение действующей Session session-1 из одного синтетического источника YouTube.
// text допускает буквальный HTML-подобный текст, но не JSON-разделители и управляющие символы.
inline QByteArray liveMessage(quint64 seq, const QByteArray &text)
{
	return R"({"session_id":"session-1","chat_source_id":"source-1","seq":)" + QByteArray::number(seq) +
	       R"(,"provider":"youtube","channel_id":"channel-1","provider_message_id":"yt-)" +
	       QByteArray::number(seq) +
	       R"(","received_at":"2026-10-25T10:00:00Z","author":{"id":"author-1","display_name":"Автор эфира"},)"
	       R"("text":")" +
	       text + R"(","parts":[],"badges":[],"kind":"message"})";
}

// Создаёт согласованный snapshot с буквальным streamId и cursor. session включает данные синтетического источника.
// messages содержит ноль или несколько подготовленных объектов без внешних скобок.
inline QByteArray snapshot(const QByteArray &streamId, const QByteArray &cursor, bool session = false,
			   const QByteArray &messages = {})
{
	// context хранит Session, публичную конфигурацию и наблюдаемый статус либо пустые значения периода ожидания.
	const QByteArray context =
		session ? R"("session":{"session_id":"session-1"},"sources":[{"id":"source-1","revision":1,)"
			  R"("created_at":"2026-10-25T09:00:00Z","updated_at":"2026-10-25T09:00:00Z",)"
			  R"("destination_id":"destination-1","account_id":"account-1","provider":"youtube",)"
			  R"("name":"Источник эфира","enabled":true,"channel_hint":"channel-1",)"
			  R"("options":{"version":1,"youtube":{}}}],"statuses":[{"source_id":"source-1",)"
			  R"("state":"CONNECTED","reason":"","changed_at":"2026-10-25T10:00:00Z","dropped":0}])"
			: R"("session":null,"sources":[],"statuses":[])";
	return R"({"stream_id":")" + streamId + "\"," + context + R"(,"messages":[)" + messages + R"(],"cursor":")" +
	       cursor + "\"}";
}

// Формирует SSE-оболочку с совпадающими event/kind и id/cursor. fields содержит дополнительные
// поля события с начальной запятой, например session_id либо message.
inline QByteArray frame(const QByteArray &kind, const QByteArray &cursor, const QByteArray &fields = {})
{
	return "id: " + cursor + "\nevent: " + kind + "\ndata: {\"kind\":\"" + kind + "\",\"cursor\":\"" + cursor +
	       "\",\"reason\":\"\"" + fields + "}\n\n";
}

// Помещает подготовленное сообщение в кадр одной Session либо предэфирного генератора.
inline QByteArray messageFrame(const QByteArray &cursor, const QByteArray &message, bool session = false)
{
	return frame("chat.message", cursor,
		     (session ? QByteArray(R"(,"session_id":"session-1")") : QByteArray{}) + R"(,"message":)" +
			     message);
}

} // namespace chat_fixture
