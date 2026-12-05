#include "api/chat-dto.hpp"
#include "api/chat-target.hpp"
#include "api/sse-parser.hpp"
#include "fixtures/chat-wire.hpp"

#include <QTest>

#include <limits>

using namespace gost::api;

// Проверяет разбор ссылки и документированные границы Chat DTO без HTTP-соединения.
class ChatApiTest final : public QObject {
	Q_OBJECT

private slots:
	// Проверяет URL-кодирование одного Stream, сохраняя различие между плюсами и пробелами.
	void linkSeparatesOriginAndOpaqueSegment();
	// Задаёт неполные, неоднозначные и чужие ссылки.
	void invalidLink_data();
	// Проверяет отказ разбирать ссылки вне контракта страницы оверлея.
	void invalidLink();
	// Задаёт числа вне U64 и JSON-типы, несовместимые с полем seq.
	void snapshotRejectsInvalidSequence_data();
	// Проверяет отказ принимать неточное или несогласованное значение seq из снимка.
	void snapshotRejectsInvalidSequence();
	// Проверяет точность счётчика потерь без создания строки сообщения и соответствие заголовков SSE.
	void gapRequiresMatchingEnvelopeAndExactCount();
	// Проверяет отказ принимать снимок другого потока и снимок с отозванным разбором.
	void snapshotRequiresRequestedStreamAndActiveRead();
};

void ChatApiTest::linkSeparatesOriginAndOpaqueSegment()
{
	// input включает Unicode, слеш, знак вопроса, знаки + и дополнительный параметр страницы.
	const QString input = QStringLiteral("https://chat.example.invalid:8443/chat/overlay?"
					     "stream_id=cam%2F%D0%BC%3F%2B+west&theme=dark");
	// target хранит только origin и идентификатор для сетевого запроса, оставляя исходную ссылку для настроек.
	const auto target = ChatTarget::fromUrl(input);
	QVERIFY(target);
	QCOMPARE(target->origin(), QUrl(QStringLiteral("https://chat.example.invalid:8443")));
	QCOMPARE(target->streamId(), QStringLiteral("cam/м?+ west"));
	QCOMPARE(target->overlayUrl(), QUrl(input));
	QCOMPARE(ChatTarget::apiPath(target->streamId(), QLatin1String("snapshot")),
		 QStringLiteral("/chat/streams/cam%2F%D0%BC%3F%2B%20west/snapshot"));
}

void ChatApiTest::invalidLink_data()
{
	QTest::addColumn<QString>("url");
	QTest::newRow("relative") << QStringLiteral("/chat/overlay?stream_id=one");
	QTest::newRow("ftp") << QStringLiteral("ftp://chat.example.invalid/chat/overlay?stream_id=one");
	QTest::newRow("wrong-path") << QStringLiteral("https://chat.example.invalid/overlay?stream_id=one");
	QTest::newRow("absent-id") << QStringLiteral("https://chat.example.invalid/chat/overlay");
	QTest::newRow("empty-id") << QStringLiteral("https://chat.example.invalid/chat/overlay?stream_id=");
	QTest::newRow("duplicate-id") << QStringLiteral("https://chat.example.invalid/chat/overlay?"
							"stream_id=one&stream%5Fid=one");
	QTest::newRow("invalid-encoding") << QStringLiteral("https://chat.example.invalid/chat/overlay?stream_id=%ff");
	QTest::newRow("userinfo") << QStringLiteral("https://name@chat.example.invalid/chat/overlay?stream_id=one");
	QTest::newRow("fragment") << QStringLiteral("https://chat.example.invalid/chat/overlay?stream_id=one#theme");
}

void ChatApiTest::invalidLink()
{
	// url содержит один недопустимый вариант полной ссылки.
	QFETCH(QString, url);
	QVERIFY(!ChatTarget::fromUrl(url));
}

void ChatApiTest::snapshotRejectsInvalidSequence_data()
{
	QTest::addColumn<QByteArray>("sequence");
	QTest::newRow("zero") << QByteArray("0");
	QTest::newRow("negative") << QByteArray("-1");
	QTest::newRow("fraction") << QByteArray("1.5");
	QTest::newRow("string") << QByteArray("\"9007199254740993\"");
	QTest::newRow("overflow") << QByteArray("18446744073709551616");
}

void ChatApiTest::snapshotRejectsInvalidSequence()
{
	// sequence содержит исходное представление поля seq; message заменяет только это поле допустимой записи.
	QFETCH(QByteArray, sequence);
	auto message = chat_fixture::testMessage(1, "Тест");
	message.replace("\"seq\":1", "\"seq\":" + sequence);
	QVERIFY(!decodeChatSnapshot(chat_fixture::snapshot("camera", "waiting", false, message),
				    QStringLiteral("camera"), {}));
}

void ChatApiTest::gapRequiresMatchingEnvelopeAndExactCount()
{
	// frame содержит весь документированный счётчик потерь и внешние поля SSE.
	SSEFrame frame{QStringLiteral("chat.gap"), QStringLiteral("gap-1"),
		       R"({"kind":"chat.gap","cursor":"gap-1","reason":"upstream_gap","lost":18446744073709551615})"};
	// event хранит потерю отдельно от обычной реплики.
	const auto event = decodeChatEvent(frame);
	QVERIFY(event && event->gap);
	QCOMPARE(event->gap->lost, std::numeric_limits<quint64>::max());
	QCOMPARE(event->gap->reason, QStringLiteral("upstream_gap"));
	QVERIFY(!event->message);

	frame.id = QStringLiteral("other");
	QVERIFY(!decodeChatEvent(frame));
	frame.id = QStringLiteral("gap-1");
	frame.event = QStringLiteral("chat.cleared");
	QVERIFY(!decodeChatEvent(frame));

	frame = {QStringLiteral("resync_required"), QStringLiteral("unexpected"),
		 R"({"kind":"resync_required","cursor":"other","reason":""})"};
	QVERIFY(!decodeChatEvent(frame));
	frame = {QStringLiteral("chat.cleared"), QStringLiteral("unexpected"),
		 R"({"kind":"resync_required","cursor":"unexpected","reason":""})"};
	QVERIFY(!decodeChatEvent(frame));
}

void ChatApiTest::snapshotRequiresRequestedStreamAndActiveRead()
{
	// body содержит успешный снимок одного потока, cancel имитирует отзыв разбора до начала обработки.
	const auto body = chat_fixture::snapshot("camera", "waiting");
	std::stop_source cancel;
	QVERIFY(decodeChatSnapshot(body, QStringLiteral("camera"), cancel.get_token()));
	QVERIFY(!decodeChatSnapshot(body, QStringLiteral("other"), cancel.get_token()));
	cancel.request_stop();
	QVERIFY(!decodeChatSnapshot(body, QStringLiteral("camera"), cancel.get_token()));
}

QTEST_GUILESS_MAIN(ChatApiTest)
#include "chat-api-test.moc"
