#pragma once

#include "api/models.hpp"
#include <deque>
#include <stop_token>
#include <vector>

namespace gost::api {

struct SSEFrame;

// Пределы содержимого Chat API отделены от бюджетов медиатранспорта.
inline constexpr qsizetype chatSnapshotBytes = 20 * 1024 * 1024;
// Бюджет небольших HTTP-ответов действий и диагностики отказа снимка.
inline constexpr qsizetype chatProblemBytes = 16 * 1024;
// Полный кадр включает заголовки SSE и JSON.
inline constexpr qsizetype chatFrameBytes = 128 * 1024;
// Максимальное число строк в удерживаемом хвосте.
inline constexpr size_t chatHistoryEntries = 1000;
// Бюджет сохраняемой проекции строк в памяти клиента.
inline constexpr qsizetype chatHistoryBytes = 16 * 1024 * 1024;
// Ограничивает число оперативных статусов отдельно от истории.
inline constexpr size_t chatStatusEntries = 4096;

/** Содержит текстовую проекцию записи и доказуемую сервером принадлежность к источнику и эпохе. */
struct ChatMessage {
	// sessionId пуст у сообщений генератора до появления реальной Session.
	QString sessionId;
	// sourceId сохраняет исходный идентификатор ChatSource и пуст у тестовой записи.
	QString sourceId;
	// seq хранит точный серверный порядок в пределах одной эпохи.
	quint64 seq = 0;
	// provider хранит значение с провода, включая test для локального генератора сервера.
	QString provider;
	// testProvider хранит площадку, которую имитирует генератор.
	QString testProvider;
	// author содержит буквальное отображаемое имя без разметки.
	QString author;
	// text содержит буквальный текст записи, в том числе текстовое представление эмодзи.
	QString text;
	// kind отличает обычное сообщение от поддерживаемого системного события площадки.
	QString kind;

	/** Возвращает площадку для отображения метки, в том числе у синтетической записи. */
	const QString &effectiveProvider() const noexcept { return testProvider.isEmpty() ? provider : testProvider; }
	/** Оценивает хранимую UTF-16 проекцию по размерам строк и объекта. */
	qsizetype retainedBytes() const noexcept;
};

/** Содержит наблюдаемое состояние одного источника отдельно от текста ленты. */
struct ChatSourceStatus {
	// sourceId связывает оперативное состояние с неизменным идентификатором источника.
	QString sourceId;
	// state хранит подтверждённое серверное состояние чтения площадки.
	QString state;
	// reason содержит машиночитаемую причину или пустую строку.
	QString reason;
	// changedAt содержит исходную метку времени изменения статуса.
	QString changedAt;
	// dropped содержит точный счётчик локально отброшенных сообщений этого источника.
	quint64 dropped = 0;
};

/** Содержит отдельно наблюдаемую потерю событий без фиктивной строки в ленте. */
struct ChatGap {
	// lost содержит число известных серверу потерь, в том числе ноль.
	quint64 lost = 0;
	// reason хранит причину, переданную вместе с числом потерь.
	QString reason;
};

/** Объединяет согласованную историю, её объём и старший применённый seq одной эпохи. */
struct ChatHistory {
	// messages удерживает последние строки в порядке приёма сервером.
	std::deque<ChatMessage> messages;
	// bytes учитывает проекцию строк, которая ещё находится в messages.
	qsizetype bytes = 0;
	// watermark сохраняется при chat.cleared и подавляет повтор ранее применённого seq.
	quint64 watermark = 0;

	/** Добавляет строку с новым seq и вытесняет старейшие строки, вышедшие за бюджет. */
	bool append(ChatMessage message);
	/** Освобождает текст и его бюджет, сохраняя старший применённый seq. */
	void clear() noexcept;
};

/** Содержит атомарное начальное состояние после разбора полного ответа снимка. */
struct ChatSnapshot {
	// sessionId пуст, пока Chat API наблюдает ожидание эфира или тестовую ленту.
	QString sessionId;
	// cursor задаёт непрозрачную точку подписки для этого снимка.
	QString cursor;
	// history хранит только упорядоченные строки снимка.
	ChatHistory history;
	// statuses содержит оперативные статусы источников на той же границе.
	std::vector<ChatSourceStatus> statuses;
};

/** Содержит одно проверенное событие Chat SSE с нагрузкой, применимой к его виду. */
struct ChatEvent {
	/** Определяет семантику поля kind кадра. */
	enum class Kind { Message, SourceStatus, Gap, Cleared, Resync, SessionClosed };

	// kind определяет, какая полезная нагрузка заполнена.
	Kind kind = Kind::Resync;
	// cursor равен id SSE и становится подтверждённым после применения.
	QString cursor;
	// sessionId связывает событие с реальной Session и пуст у наблюдения до эфира.
	QString sessionId;
	// message заполнено только для chat.message.
	std::optional<ChatMessage> message;
	// status заполнено только для chat.source_status.
	std::optional<ChatSourceStatus> status;
	// gap заполнено только для chat.gap.
	std::optional<ChatGap> gap;
};

/** Проверяет границы и допустимые для HTTP символы непрозрачного серверного cursor. */
bool validChatCursor(const QString &cursor);
/** Разбирает полный снимок выбранного потока с точными числами и проверками отмены. */
std::optional<ChatSnapshot> decodeChatSnapshot(const QByteArray &body, const QString &streamId, std::stop_token stop);
/** Разбирает один кадр и проверяет совпадение имён и курсоров в SSE и JSON. */
std::optional<ChatEvent> decodeChatEvent(const SSEFrame &frame);
/** Проверяет интервал, подтверждённый Chat API в ответе на test/start. */
bool decodeChatTestStarted(const QByteArray &body);
} // namespace gost::api
