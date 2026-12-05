#pragma once

#include <QUrl>
#include <optional>

namespace gost::api {

/** Содержит применённую ссылку оверлея и точный адрес её потока в Chat API. */
class ChatTarget {
public:
	/** Разбирает полный HTTP(S) URL оверлея с единственным непустым stream_id. */
	static std::optional<ChatTarget> fromUrl(const QString &url);
	/** Возвращает исходный адрес HTTP(S) без пути, дополнительных параметров и стандартного порта. */
	const QUrl &origin() const noexcept { return origin_; }
	/** Возвращает декодированный идентификатор без замены разделителей или нормализации текста. */
	const QString &streamId() const noexcept { return streamId_; }
	/** Возвращает полную принятую ссылку для сохранения и повторного показа на странице настроек. */
	const QUrl &overlayUrl() const noexcept { return overlayUrl_; }
	/** Считает одну серверную ленту общей для ссылок с разными дополнительными параметрами страницы. */
	bool operator==(const ChatTarget &other) const noexcept;
	/** Проверяет, что ID остаётся одним сегментом после нормализации пути Qt. */
	static bool validStreamId(const QString &streamId);
	/** Строит относительный маршрут после /api/v1 с точным Stream, закодированным одним сегментом. */
	static QString apiPath(const QString &streamId, QLatin1StringView resource);

private:
	/** Сохраняет уже проверенные адрес, идентификатор потока и полную ссылку. */
	ChatTarget(QUrl origin, QString streamId, QUrl overlayUrl);
	// origin_ адресует только сервер Chat API.
	QUrl origin_;
	// streamId_ хранит исходный идентификатор в декодированном виде.
	QString streamId_;
	// overlayUrl_ сохраняет параметры страницы, которые не отправляются в API.
	QUrl overlayUrl_;
};
} // namespace gost::api
