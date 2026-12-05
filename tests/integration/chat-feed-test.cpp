#include "api/chat-target.hpp"
#include "core/chat-feed-controller.hpp"
#include "fixtures/chat-wire.hpp"
#include "fixtures/http-server.hpp"

#include <QEventLoop>
#include <QJsonDocument>
#include <QJsonObject>
#include <QTest>
#include <QTimer>
#include <QUrlQuery>

#include <limits>

using gost::ChatFeedController;
using gost::api::ChatTarget;

namespace {

// wireTimeoutMs ограничивает ожидание одного локального HTTP-обмена или обновления модели.
constexpr int wireTimeoutMs = 3000;

// Строит ссылку для синтетического потока streamId на свободном порту сервера.
ChatTarget targetFor(const HttpServer &server, const QString &streamId)
{
	return ChatTarget::fromUrl(server.origin().toString() + QStringLiteral("/chat/overlay?stream_id=") + streamId)
		.value();
}

// Возвращает значение заголовка name без учёта регистра имени.
QByteArray header(const HttpServer::Request &request, const QByteArray &name)
{
	// line содержит очередную исходную строку, separator отделяет имя заголовка от значения.
	for (const auto &line : request.headers.split('\n')) {
		const auto separator = line.indexOf(':');
		if (separator >= 0 && line.first(separator).compare(name, Qt::CaseInsensitive) == 0)
			return line.mid(separator + 1).trimmed();
	}
	return {};
}

// Проверяет передачу единственного согласованного cursor при запросе событий на root.
void verifyCursor(const HttpServer::Request &request, const QByteArray &root, const QByteArray &cursor,
		  bool initial = false)
{
	// url хранит исходный маршрут в кодировке HTTP, query извлекает значения непрозрачной позиции,
	// values выявляет дублирование query, lastId содержит альтернативный заголовок возобновления.
	const auto url = QUrl::fromEncoded(request.target);
	const QUrlQuery query(url);
	const auto values = query.allQueryItemValues(QStringLiteral("cursor"), QUrl::FullyDecoded);
	const auto lastId = header(request, "Last-Event-ID");
	QCOMPARE(request.method, QByteArray("GET"));
	QCOMPARE(url.path(QUrl::FullyEncoded).toLatin1(), root + "/events");
	QVERIFY(values.size() <= 1);
	QVERIFY(!values.isEmpty() || (!initial && !lastId.isEmpty()));
	if (!values.isEmpty())
		QCOMPARE(values.constFirst().toUtf8(), cursor);
	if (cursor.contains('+') && !values.isEmpty())
		QVERIFY(url.query(QUrl::FullyEncoded).toUpper().contains(QStringLiteral("%2B")));
	if (!lastId.isEmpty())
		QCOMPARE(lastId, cursor);
}

// Оставляет event loop активным в течение ограниченного окна для наблюдения отсутствия повторной отправки.
void observeNoReplay()
{
	// loop обрабатывает сетевые события Qt до сигнала одноразового таймера.
	QEventLoop loop;
	QTimer::singleShot(650, &loop, &QEventLoop::quit);
	loop.exec();
}

} // namespace

// Проверяет запросы, ответы и публичное состояние контроллера с реальным Qt Network на loopback.
class ChatFeedTest final : public QObject {
	Q_OBJECT

private slots:
	// Проверяет пустую Session, числовые границы и буквальную проекцию тестовых сообщений.
	void snapshotWithTestHistoryKeepsExactSequence();
	// Проверяет ожидание, запуск/остановку генератора, переход в эфир и отзыв закрытой Session.
	void waitingTestFeedHandsOffToLiveAndCloses();
	// Проверяет восстановление с применённого id и отказ принять неполный или несогласованный кадр.
	void reconnectUsesOnlyAppliedId();
	// Проверяет Clear до пустого снимка и синхронизацию после 204 через новый снимок.
	void clearWithoutReadyFeed();
	// Проверяет границу очистки в эфире и сохранение последующих сообщений при задержке 204.
	void delayedClearAckPreservesPostClearMessages();
	// Проверяет новую тестовую эпоху с пустым snapshot и начальным seq после Clear.
	void waitingClearCanReconcileWithNewEpoch();
	// Проверяет смену реальной эпохи с тем же session_id и явный переход в ожидание.
	void closedChatAcceptsNewEpochForSameSession();
	// Задаёт все три операции, для которых потеря ответа оставляет исход неопределённым.
	void lostAcknowledgmentNeverReplays_data();
	// Проверяет один полный POST на TCP-сервере, включая команды без тела.
	void lostAcknowledgmentNeverReplays();
	// Задаёт смену сохранённой ссылки и смену подтверждённого профиля при той же ссылке.
	void contextReplacementDropsOldReadAndCommand_data();
	// Проверяет немедленный отзыв старой истории и неприменимость отложенных ответов.
	void contextReplacementDropsOldReadAndCommand();
};

void ChatFeedTest::snapshotWithTestHistoryKeepsExactSequence()
{
	// server и feed соединяются только на эфемерном порту этого теста.
	HttpServer server;
	ChatFeedController feed;
	QVERIFY(server.listen());
	// root использует синонимичные форме URL символы внутри одного закодированного сегмента.
	const QByteArray root("/api/v1/chat/streams/camera%2Fwest");
	// Лямбда отдаёт две тестовые строки с соседними значениями, различимыми только без double,
	// и максимальное значение uint64; подписку оставляет открытой.
	server.handler = [&](const HttpServer::Request &request) {
		if (request.target == root + "/snapshot")
			HttpServer::reply(
				request,
				chat_fixture::snapshot(
					"camera/west", "initial+literal", false,
					chat_fixture::testMessage(9007199254740992ULL, "Первая") + "," +
						chat_fixture::testMessage(9007199254740993ULL, "<b>Вторая</b>") + "," +
						chat_fixture::testMessage(std::numeric_limits<quint64>::max(),
									  "Последняя")));
		else
			HttpServer::stream(request, ": connected\n\n");
	};
	feed.configure(QStringLiteral("profile-a"), targetFor(server, QStringLiteral("camera%2Fwest")));
	QTRY_COMPARE_WITH_TIMEOUT(server.requests.size(), 2, wireTimeoutMs);
	QCOMPARE(server.requests.first().target, root + "/snapshot");
	verifyCursor(server.requests.at(1), root, "initial+literal", true);
	QCOMPARE(feed.messages().size(), size_t{3});
	QCOMPARE(feed.messages().at(0).seq, quint64{9007199254740992ULL});
	QCOMPARE(feed.messages().at(1).seq, quint64{9007199254740993ULL});
	QCOMPARE(feed.messages().at(1).text, QStringLiteral("<b>Вторая</b>"));
	QCOMPARE(feed.messages().at(1).author, QStringLiteral("Автор <теста>"));
	QCOMPARE(feed.messages().at(1).effectiveProvider(), QStringLiteral("twitch"));
	QCOMPARE(feed.messages().back().seq, std::numeric_limits<quint64>::max());
}

void ChatFeedTest::waitingTestFeedHandsOffToLiveAndCloses()
{
	// server и feed живут в пределах проверки; root адресует один поток во всех его состояниях.
	HttpServer server;
	ChatFeedController feed;
	const QByteArray root("/api/v1/chat/streams/camera");
	QVERIFY(server.listen());
	// Лямбда принимает команды по мере поступления; тест явно управляет последовательностью снимков и событий.
	server.handler = [&](const HttpServer::Request &request) {
		if (request.target.startsWith(root + "/events?"))
			HttpServer::stream(request, ": connected\n\n");
	};
	feed.configure(QStringLiteral("profile-a"), targetFor(server, QStringLiteral("camera")));
	QTRY_COMPARE_WITH_TIMEOUT(server.requests.size(), 1, wireTimeoutMs);
	QCOMPARE(server.requests.at(0).target, root + "/snapshot");
	HttpServer::reply(server.requests.at(0), chat_fixture::snapshot("camera", "waiting"));
	QTRY_COMPARE_WITH_TIMEOUT(server.requests.size(), 2, wireTimeoutMs);
	verifyCursor(server.requests.at(1), root, "waiting", true);
	QVERIFY(feed.messages().empty());

	feed.startTest();
	QTRY_COMPARE_WITH_TIMEOUT(server.requests.size(), 3, wireTimeoutMs);
	QCOMPARE(server.requests.at(2).method, QByteArray("POST"));
	QCOMPARE(server.requests.at(2).target, root + "/test/start");
	QCOMPARE(QJsonDocument::fromJson(server.requests.at(2).body).object(),
		 (QJsonObject{{QStringLiteral("interval_ms"), 1000}}));
	HttpServer::reply(server.requests.at(2), R"({"interval_ms":1000})");
	QVERIFY(server.requests.at(1).socket);
	server.requests.at(1).socket->write(chat_fixture::messageFrame("test-1", chat_fixture::testMessage(1, "Тест")));
	QTRY_VERIFY_WITH_TIMEOUT(!feed.operationPending() && feed.messages().size() == 1, wireTimeoutMs);
	QCOMPARE(feed.messages().front().text, QStringLiteral("Тест"));

	feed.stopTest();
	QTRY_COMPARE_WITH_TIMEOUT(server.requests.size(), 4, wireTimeoutMs);
	QCOMPARE(server.requests.at(3).method, QByteArray("POST"));
	QCOMPARE(server.requests.at(3).target, root + "/test/stop");
	QVERIFY(server.requests.at(3).body.isEmpty());
	HttpServer::reply(server.requests.at(3), {}, 204);
	QTRY_VERIFY_WITH_TIMEOUT(!feed.operationPending(), wireTimeoutMs);
	QCOMPARE(feed.messages().size(), size_t{1});
	QCOMPARE(feed.messages().front().text, QStringLiteral("Тест"));

	QVERIFY(server.requests.at(1).socket);
	server.requests.at(1).socket->write(chat_fixture::frame("resync_required", "epoch-change"));
	server.requests.at(1).socket->disconnectFromHost();
	QTRY_COMPARE_WITH_TIMEOUT(server.requests.size(), 5, wireTimeoutMs);
	QCOMPARE(server.requests.at(4).target, root + "/snapshot");
	HttpServer::reply(server.requests.at(4), chat_fixture::snapshot("camera", "live", true));
	QTRY_COMPARE_WITH_TIMEOUT(server.requests.size(), 6, wireTimeoutMs);
	verifyCursor(server.requests.at(5), root, "live", true);
	QVERIFY(feed.messages().empty());
	QCOMPARE(feed.sourceStatuses().size(), size_t{1});
	QVERIFY(server.requests.at(5).socket);
	server.requests.at(5).socket->write(
		chat_fixture::messageFrame("live-1", chat_fixture::liveMessage(1, "Эфир"), true));
	QTRY_COMPARE_WITH_TIMEOUT(feed.messages().size(), size_t{1}, wireTimeoutMs);
	QCOMPARE(feed.messages().front().text, QStringLiteral("Эфир"));

	feed.startTest();
	QTRY_COMPARE_WITH_TIMEOUT(server.requests.size(), 7, wireTimeoutMs);
	QCOMPARE(server.requests.at(6).target, root + "/test/start");
	HttpServer::reply(server.requests.at(6), R"({"status":409,"title":"Conflict","code":"session_running"})", 409,
			  "application/problem+json");
	QTRY_VERIFY_WITH_TIMEOUT(!feed.operationPending(), wireTimeoutMs);
	QCOMPARE(feed.messages().size(), size_t{1});
	QCOMPARE(feed.messages().front().text, QStringLiteral("Эфир"));

	QVERIFY(server.requests.at(5).socket);
	// Сервер удерживает соединение после терминального кадра, чтобы отличить реакцию клиента от EOF.
	server.requests.at(5).socket->write(
		chat_fixture::frame("chat.session_closed", "live-closed", R"(,"session_id":"session-1")"));
	QTRY_COMPARE_WITH_TIMEOUT(server.requests.size(), 8, wireTimeoutMs);
	QCOMPARE(server.requests.at(7).target, root + "/snapshot");
	QVERIFY(feed.messages().empty());
	QVERIFY(feed.sourceStatuses().empty());
}

void ChatFeedTest::reconnectUsesOnlyAppliedId()
{
	// server моделирует обрыв, удерживаемый ответ и следующий снимок; feed выполняет реальный reconnect.
	HttpServer server;
	ChatFeedController feed;
	const QByteArray root("/api/v1/chat/streams/camera");
	QVERIFY(server.listen());
	feed.configure(QStringLiteral("profile-a"), targetFor(server, QStringLiteral("camera")));
	QTRY_COMPARE_WITH_TIMEOUT(server.requests.size(), 1, wireTimeoutMs);
	HttpServer::reply(server.requests.at(0), chat_fixture::snapshot("camera", "initial"));
	QTRY_COMPARE_WITH_TIMEOUT(server.requests.size(), 2, wireTimeoutMs);
	verifyCursor(server.requests.at(1), root, "initial", true);
	HttpServer::stream(server.requests.at(1),
			   ": heartbeat\n\n" +
				   chat_fixture::messageFrame("applied", chat_fixture::testMessage(1, "Первая")));
	QTRY_COMPARE_WITH_TIMEOUT(feed.messages().size(), size_t{1}, wireTimeoutMs);
	QVERIFY(server.requests.at(1).socket);
	// tail имитирует второе событие, оборванное до обязательной пустой строки.
	auto tail = chat_fixture::messageFrame("partial", chat_fixture::testMessage(2, "Неполная"));
	tail.chop(1);
	server.requests.at(1).socket->write(tail);
	server.requests.at(1).socket->disconnectFromHost();

	QTRY_COMPARE_WITH_TIMEOUT(server.requests.size(), 3, wireTimeoutMs);
	verifyCursor(server.requests.at(2), root, "applied");
	QCOMPARE(feed.messages().size(), size_t{1});
	QCOMPARE(feed.messages().front().text, QStringLiteral("Первая"));
	// invalid сохраняет прежний seq для replay, добавляет допустимую реплику и в конце расходящиеся SSE id и cursor.
	QByteArray invalid = chat_fixture::frame("resync_required", "bad-json");
	invalid.replace("id: bad-json", "id: bad-header");
	HttpServer::stream(server.requests.at(2),
			   chat_fixture::messageFrame("applied", chat_fixture::testMessage(1, "Дубликат")) +
				   chat_fixture::messageFrame("next", chat_fixture::testMessage(2, "Вторая")));
	QTRY_COMPARE_WITH_TIMEOUT(feed.messages().size(), size_t{2}, wireTimeoutMs);
	QCOMPARE(feed.messages().front().text, QStringLiteral("Первая"));
	QCOMPARE(feed.messages().back().text, QStringLiteral("Вторая"));
	QVERIFY(server.requests.at(2).socket);
	server.requests.at(2).socket->write(invalid);
	QTRY_COMPARE_WITH_TIMEOUT(server.requests.size(), 4, wireTimeoutMs);
	QCOMPARE(server.requests.at(3).target, root + "/snapshot");
	HttpServer::reply(server.requests.at(3), chat_fixture::snapshot("camera", "fresh"));
	QTRY_COMPARE_WITH_TIMEOUT(server.requests.size(), 5, wireTimeoutMs);
	verifyCursor(server.requests.at(4), root, "fresh", true);
	HttpServer::reply(server.requests.at(4), {}, 204);
	observeNoReplay();
	QCOMPARE(server.requests.size(), 5);
	QVERIFY(feed.messages().empty());
}

void ChatFeedTest::clearWithoutReadyFeed()
{
	// server удерживает исходный GET; feed должен отправить POST независимо от чтения.
	HttpServer server;
	ChatFeedController feed;
	const QByteArray root("/api/v1/chat/streams/camera");
	QVERIFY(server.listen());
	feed.configure(QStringLiteral("profile-a"), targetFor(server, QStringLiteral("camera")));
	QTRY_COMPARE_WITH_TIMEOUT(server.requests.size(), 1, wireTimeoutMs);
	QCOMPARE(server.requests.at(0).target, root + "/snapshot");
	QVERIFY(feed.messages().empty());
	feed.clear();
	QTRY_COMPARE_WITH_TIMEOUT(server.requests.size(), 2, wireTimeoutMs);
	QCOMPARE(server.requests.at(1).method, QByteArray("POST"));
	QCOMPARE(server.requests.at(1).target, root + "/clear");
	QVERIFY(server.requests.at(1).body.isEmpty());
	HttpServer::reply(server.requests.at(1), {}, 204);
	QTRY_COMPARE_WITH_TIMEOUT(server.requests.size(), 3, wireTimeoutMs);
	QCOMPARE(server.requests.at(2).target, root + "/snapshot");
	HttpServer::reply(server.requests.at(0),
			  chat_fixture::snapshot("camera", "old", false, chat_fixture::testMessage(1, "До очистки")));
	HttpServer::reply(server.requests.at(2), chat_fixture::snapshot("camera", "clear-result", false,
									chat_fixture::testMessage(2, "После очистки")));
	QTRY_COMPARE_WITH_TIMEOUT(server.requests.size(), 4, wireTimeoutMs);
	verifyCursor(server.requests.at(3), root, "clear-result", true);
	QCOMPARE(feed.messages().size(), size_t{1});
	QCOMPARE(feed.messages().front().text, QStringLiteral("После очистки"));
}

void ChatFeedTest::delayedClearAckPreservesPostClearMessages()
{
	// server передаёт серверную границу в SSE до HTTP-ответа; feed наблюдает обе части протокола.
	HttpServer server;
	ChatFeedController feed;
	const QByteArray root("/api/v1/chat/streams/camera");
	QVERIFY(server.listen());
	feed.configure(QStringLiteral("profile-a"), targetFor(server, QStringLiteral("camera")));
	QTRY_COMPARE_WITH_TIMEOUT(server.requests.size(), 1, wireTimeoutMs);
	HttpServer::reply(server.requests.at(0),
			  chat_fixture::snapshot("camera", "live-1", true, chat_fixture::liveMessage(1, "До очистки")));
	QTRY_COMPARE_WITH_TIMEOUT(server.requests.size(), 2, wireTimeoutMs);
	HttpServer::stream(server.requests.at(1), ": connected\n\n");
	QCOMPARE(feed.messages().size(), size_t{1});
	QCOMPARE(feed.messages().front().text, QStringLiteral("До очистки"));
	feed.clear();
	QTRY_COMPARE_WITH_TIMEOUT(server.requests.size(), 3, wireTimeoutMs);
	QCOMPARE(server.requests.at(2).method, QByteArray("POST"));
	QCOMPARE(server.requests.at(2).target, root + "/clear");
	QVERIFY(server.requests.at(2).body.isEmpty());
	QVERIFY(feed.operationPending());
	feed.stopTest();
	QCOMPARE(feed.messages().size(), size_t{1});
	QCOMPARE(feed.messages().front().text, QStringLiteral("До очистки"));
	QVERIFY(server.requests.at(1).socket);
	server.requests.at(1).socket->write(
		chat_fixture::frame("chat.cleared", "clear-1", R"(,"session_id":"session-1")") +
		chat_fixture::messageFrame("repeat-1", chat_fixture::liveMessage(1, "Дубликат"), true) +
		chat_fixture::messageFrame("live-2", chat_fixture::liveMessage(2, "После очистки"), true));
	QTRY_VERIFY_WITH_TIMEOUT(feed.messages().size() == 1 &&
					 feed.messages().front().text == QStringLiteral("После очистки"),
				 wireTimeoutMs);
	QVERIFY(feed.operationPending());
	HttpServer::reply(server.requests.at(2), {}, 204);
	QTRY_COMPARE_WITH_TIMEOUT(server.requests.size(), 4, wireTimeoutMs);
	QCOMPARE(server.requests.at(3).method, QByteArray("GET"));
	QCOMPARE(server.requests.at(3).target, root + "/snapshot");
	QCOMPARE(feed.messages().size(), size_t{1});
	QCOMPARE(feed.messages().front().text, QStringLiteral("После очистки"));
	HttpServer::reply(server.requests.at(3), chat_fixture::snapshot("camera", "live-2", true,
									chat_fixture::liveMessage(2, "После очистки")));
	QTRY_COMPARE_WITH_TIMEOUT(server.requests.size(), 5, wireTimeoutMs);
	verifyCursor(server.requests.at(4), root, "live-2", true);
	QCOMPARE(feed.messages().size(), size_t{1});
	QCOMPARE(feed.messages().front().seq, quint64{2});
	QCOMPARE(server.requests.size(), 5);
}

void ChatFeedTest::waitingClearCanReconcileWithNewEpoch()
{
	// server имитирует перезапуск backend за границей Clear, feed остаётся на прежней цели.
	HttpServer server;
	ChatFeedController feed;
	QVERIFY(server.listen());
	feed.configure(QStringLiteral("profile-a"), targetFor(server, QStringLiteral("camera")));
	QTRY_COMPARE_WITH_TIMEOUT(server.requests.size(), 1, wireTimeoutMs);
	HttpServer::reply(server.requests.at(0), chat_fixture::snapshot("camera", "old-pos", false,
									chat_fixture::testMessage(99, "Старая эпоха")));
	QTRY_COMPARE_WITH_TIMEOUT(server.requests.size(), 2, wireTimeoutMs);
	HttpServer::stream(server.requests.at(1), ": connected\n\n");
	feed.clear();
	QTRY_COMPARE_WITH_TIMEOUT(server.requests.size(), 3, wireTimeoutMs);
	HttpServer::reply(server.requests.at(2), {}, 204);
	QTRY_COMPARE_WITH_TIMEOUT(server.requests.size(), 4, wireTimeoutMs);
	HttpServer::reply(server.requests.at(3), chat_fixture::snapshot("camera", "new-pos"));
	QTRY_COMPARE_WITH_TIMEOUT(server.requests.size(), 5, wireTimeoutMs);
	QVERIFY(feed.messages().empty());
	HttpServer::stream(server.requests.at(4),
			   chat_fixture::messageFrame("new-first", chat_fixture::testMessage(1, "Новый генератор")));
	QTRY_VERIFY_WITH_TIMEOUT(feed.messages().size() == 1, wireTimeoutMs);
	QCOMPARE(feed.messages().front().text, QStringLiteral("Новый генератор"));
}

void ChatFeedTest::closedChatAcceptsNewEpochForSameSession()
{
	// server меняет оперативную ленту сохранённой Session, feed наблюдает терминальный кадр.
	HttpServer server;
	ChatFeedController feed;
	QVERIFY(server.listen());
	feed.configure(QStringLiteral("profile-a"), targetFor(server, QStringLiteral("camera")));
	QTRY_COMPARE_WITH_TIMEOUT(server.requests.size(), 1, wireTimeoutMs);
	HttpServer::reply(server.requests.at(0), chat_fixture::snapshot("camera", "before-close", true,
									chat_fixture::liveMessage(99, "Старый Hub")));
	QTRY_COMPARE_WITH_TIMEOUT(server.requests.size(), 2, wireTimeoutMs);
	HttpServer::stream(server.requests.at(1),
			   chat_fixture::frame("chat.session_closed", "close", R"(,"session_id":"session-1")"));
	QTRY_COMPARE_WITH_TIMEOUT(server.requests.size(), 3, wireTimeoutMs);
	QVERIFY(feed.messages().empty());
	HttpServer::reply(server.requests.at(2),
			  chat_fixture::snapshot("camera", "new-hub", true, chat_fixture::liveMessage(1, "Новый Hub")));
	QTRY_COMPARE_WITH_TIMEOUT(server.requests.size(), 4, wireTimeoutMs);
	QCOMPARE(feed.messages().size(), size_t{1});
	QCOMPARE(feed.messages().front().seq, quint64{1});

	// Обновление статусов в действующей Session сохраняет сообщения, пока сервер готовит снимок.
	HttpServer::stream(server.requests.at(3),
			   chat_fixture::frame("resync_required", "new-status", R"(,"session_id":"session-1")"));
	QTRY_COMPARE_WITH_TIMEOUT(server.requests.size(), 5, wireTimeoutMs);
	QCOMPARE(feed.messages().size(), size_t{1});
	HttpServer::reply(server.requests.at(4), chat_fixture::snapshot("camera", "new-status", true,
									chat_fixture::liveMessage(1, "Новый Hub")));
	QTRY_COMPARE_WITH_TIMEOUT(server.requests.size(), 6, wireTimeoutMs);
	// resync_required без session_id подтверждает отзыв прежней ленты до ответа нового снимка.
	HttpServer::stream(server.requests.at(5), chat_fixture::frame("resync_required", "waiting"));
	QTRY_COMPARE_WITH_TIMEOUT(server.requests.size(), 7, wireTimeoutMs);
	QVERIFY(feed.messages().empty());
	QVERIFY(!feed.hasLiveSession());
}

void ChatFeedTest::lostAcknowledgmentNeverReplays_data()
{
	QTest::addColumn<QByteArray>("command");
	QTest::newRow("start") << QByteArray("/test/start");
	QTest::newRow("stop") << QByteArray("/test/stop");
	QTest::newRow("clear") << QByteArray("/clear");
}

void ChatFeedTest::lostAcknowledgmentNeverReplays()
{
	// command задаёт конечную часть маршрута; root адресует источник команды.
	QFETCH(QByteArray, command);
	const QByteArray root("/api/v1/chat/streams/camera");
	// server получает и считает полные запросы; feed использует обычный сетевой транспорт команд.
	HttpServer server;
	ChatFeedController feed;
	QVERIFY(server.listen());
	// posts считает полные POST, что позволяет отличить повторы Qt от повторов контроллера.
	int posts = 0;
	// Лямбда закрывает сокет после полного POST до ответа, имитируя неопределённый результат.
	server.handler = [&](const HttpServer::Request &request) {
		if (request.method == "POST") {
			++posts;
			request.socket->abort();
		} else if (request.target == root + "/snapshot") {
			HttpServer::reply(request, chat_fixture::snapshot("camera", "waiting"));
		} else {
			HttpServer::stream(request, ": connected\n\n");
		}
	};
	feed.configure(QStringLiteral("profile-a"), targetFor(server, QStringLiteral("camera")));
	QTRY_COMPARE_WITH_TIMEOUT(server.requests.size(), 2, wireTimeoutMs);
	if (command == "/test/start")
		feed.startTest();
	else if (command == "/test/stop")
		feed.stopTest();
	else
		feed.clear();
	QTRY_VERIFY_WITH_TIMEOUT(posts > 0, wireTimeoutMs);
	QCOMPARE(server.requests.at(2).target, root + command);
	if (command != "/test/start") {
		QVERIFY(server.requests.at(2).body.isEmpty());
		QCOMPARE(header(server.requests.at(2), "Content-Length"), QByteArray("0"));
	}
	QTRY_VERIFY_WITH_TIMEOUT(!feed.operationPending(), wireTimeoutMs);
	observeNoReplay();
	QCOMPARE(posts, 1);
}

void ChatFeedTest::contextReplacementDropsOldReadAndCommand_data()
{
	QTest::addColumn<bool>("sameLink");
	QTest::newRow("new-link") << false;
	QTest::newRow("new-profile-same-link") << true;
}

void ChatFeedTest::contextReplacementDropsOldReadAndCommand()
{
	// sameLink меняет только UUID при true; выбор другой ссылки оставляет имя профиля прежним.
	QFETCH(bool, sameLink);
	// server удерживает устаревшие ответы до принятия новой цели; feed хранит только её состояние.
	HttpServer server;
	ChatFeedController feed;
	QVERIFY(server.listen());
	feed.configure(QStringLiteral("profile-a"), targetFor(server, QStringLiteral("first")));
	QTRY_COMPARE_WITH_TIMEOUT(server.requests.size(), 1, wireTimeoutMs);
	HttpServer::reply(server.requests.at(0),
			  chat_fixture::snapshot("first", "old", false, chat_fixture::testMessage(1, "Старая цель")));
	QTRY_COMPARE_WITH_TIMEOUT(server.requests.size(), 2, wireTimeoutMs);
	HttpServer::stream(server.requests.at(1), ": connected\n\n");
	QCOMPARE(feed.messages().size(), size_t{1});
	feed.clear();
	QTRY_COMPARE_WITH_TIMEOUT(server.requests.size(), 3, wireTimeoutMs);
	QCOMPARE(server.requests.at(2).target, QByteArray("/api/v1/chat/streams/first/clear"));
	QVERIFY(feed.operationPending());

	// streamId и profile обозначают принятый после переключения контекст, newRoot адресует его снимок.
	const QString streamId = sameLink ? QStringLiteral("first") : QStringLiteral("second");
	const QString profile = sameLink ? QStringLiteral("profile-b") : QStringLiteral("profile-a");
	const QByteArray newRoot = "/api/v1/chat/streams/" + streamId.toUtf8();
	feed.configure(profile, targetFor(server, streamId));
	QVERIFY(feed.messages().empty());
	QVERIFY(!feed.operationPending());
	if (server.requests.at(1).socket)
		server.requests.at(1).socket->write(
			chat_fixture::messageFrame("old-2", chat_fixture::testMessage(2, "Поздняя строка")));
	HttpServer::reply(server.requests.at(2), {}, 204);
	QTRY_COMPARE_WITH_TIMEOUT(server.requests.size(), 4, wireTimeoutMs);
	QCOMPARE(server.requests.at(3).target, newRoot + "/snapshot");
	HttpServer::reply(server.requests.at(3), chat_fixture::snapshot(streamId.toUtf8(), "new", false,
									chat_fixture::testMessage(1, "Новая цель")));
	QTRY_COMPARE_WITH_TIMEOUT(server.requests.size(), 5, wireTimeoutMs);
	verifyCursor(server.requests.at(4), newRoot, "new", true);
	QCOMPARE(feed.messages().size(), size_t{1});
	QCOMPARE(feed.messages().front().text, QStringLiteral("Новая цель"));
	feed.shutdown();
	QVERIFY(feed.messages().empty());
	QTRY_VERIFY_WITH_TIMEOUT(!server.requests.at(4).socket, wireTimeoutMs);
	QCOMPARE(server.requests.size(), 5);
}

QTEST_GUILESS_MAIN(ChatFeedTest)
#include "chat-feed-test.moc"
