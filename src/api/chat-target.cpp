#include "api/chat-target.hpp"

#include <QUrlQuery>
#include <utility>

namespace gost::api {
namespace {
/** Декодирует компонент query по правилам URLSearchParams, сохраняя различие между + и %2B. */
QByteArray formComponent(const QString &encoded)
{
	// bytes содержит ASCII-представление компонента, включая escape-последовательности.
	auto bytes = encoded.toLatin1();
	return QByteArray::fromPercentEncoding(bytes.replace('+', ' '));
}
} // namespace

ChatTarget::ChatTarget(QUrl origin, QString streamId, QUrl overlayUrl)
	: origin_(std::move(origin)),
	  streamId_(std::move(streamId)),
	  overlayUrl_(std::move(overlayUrl))
{
}

std::optional<ChatTarget> ChatTarget::fromUrl(const QString &url)
{
	// overlay сохраняет параметры исходной страницы и применяет строгую проверку синтаксиса URL.
	const QUrl overlay(url.trimmed(), QUrl::StrictMode);
	if (!overlay.isValid() ||
	    (overlay.scheme() != QLatin1String("http") && overlay.scheme() != QLatin1String("https")) ||
	    overlay.host().isEmpty() || overlay.authority(QUrl::FullyEncoded).contains(QLatin1Char('@')) ||
	    overlay.hasFragment() || overlay.path(QUrl::FullyEncoded) != QLatin1String("/chat/overlay"))
		return std::nullopt;

	// streamId принимает единственный валидный UTF-8 идентификатор, items содержат отдельно имена и значения query.
	QString streamId;
	const auto items = QUrlQuery(overlay).queryItems(QUrl::FullyEncoded);
	// item содержит закодированную пару параметра страницы, из которой нужен только stream_id.
	for (const auto &item : items) {
		if (formComponent(item.first) != "stream_id")
			continue;
		// encodedId содержит исходные байты идентификатора после декодирования query.
		const auto encodedId = formComponent(item.second);
		if (!streamId.isEmpty() || encodedId.isEmpty() || !encodedId.isValidUtf8())
			return std::nullopt;
		streamId = QString::fromUtf8(encodedId);
	}
	if (!validStreamId(streamId))
		return std::nullopt;

	// origin строится заново, чтобы параметры оверлея не могли попасть в последующие запросы.
	QUrl origin;
	origin.setScheme(overlay.scheme());
	origin.setHost(overlay.host());
	// port исключает стандартные 80/443 из идентичности выбранного сервера.
	const int port = overlay.port();
	if (port != (overlay.scheme() == QLatin1String("https") ? 443 : 80))
		origin.setPort(port);
	return ChatTarget(std::move(origin), std::move(streamId), overlay);
}

bool ChatTarget::operator==(const ChatTarget &other) const noexcept
{
	return origin_ == other.origin_ && streamId_ == other.streamId_;
}

bool ChatTarget::validStreamId(const QString &streamId)
{
	// Qt 6.11.1 разрешает dot-сегменты при построении HTTP request target, меняя адрес запроса.
	return !streamId.isEmpty() && streamId != QLatin1String(".") && streamId != QLatin1String("..");
}

QString ChatTarget::apiPath(const QString &streamId, QLatin1StringView resource)
{
	// segment кодирует символы маршрутизации, включая /, ? и %, как содержимое одного сегмента.
	const auto segment = QString::fromLatin1(QUrl::toPercentEncoding(streamId));
	// route добавляет только имя ресурса, выбранное вызывающим типизированным методом.
	QString route = QStringLiteral("/chat/streams/") + segment + QLatin1Char('/');
	return route.append(resource);
}

} // namespace gost::api
