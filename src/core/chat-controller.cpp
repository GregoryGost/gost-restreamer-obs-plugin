#include "core/chat-controller.hpp"

#include "core/settings-store.hpp"
#include "obs/frontend.hpp"

#include <QAction>
#include <QDir>
#include <QFileInfo>

#include <algorithm>
#include <cstddef>
#include <utility>

namespace gost {
namespace {

// Максимум записей, которые окно получает для отрисовки. Остаток остаётся в ограниченной ленте.
constexpr std::size_t MaxOverlayLines = 50;

// Отдельный файл использует тот же каталог OBS, что и основной файл плагина.
QString preferencesFile(const QString &settingsFile)
{
	if (settingsFile.isEmpty())
		return {};
	return QFileInfo(settingsFile).dir().absoluteFilePath(QStringLiteral("chat-settings.json"));
}

} // namespace

// Время жизни чата совпадает со временем жизни Runtime, а не с показом страницы управления.
ChatController::ChatController(Frontend &frontend, SettingsStore &settings, const QString &settingsFile,
			       TextLookup text)
	: frontend_(frontend),
	  settings_(settings),
	  text_(std::move(text)),
	  preferences_(preferencesFile(settingsFile))
{
	connect(&feed_, &ChatFeedController::stateChanged, this, &ChatController::changed);
	connect(&feed_, &ChatFeedController::messagesChanged, this, &ChatController::projectMessages);
	// При отказе показа окно меняет свой статус. Галочка должна остаться снятой.
	connect(&overlay_, &ChatOverlayWindow::stateChanged, this, [this] {
		updateMenu();
		emit changed();
	});
	setHttpTimeoutSeconds(settings_.httpTimeoutSeconds());
}

// Очищает ресурсы и при частично состоявшейся загрузке плагина.
ChatController::~ChatController()
{
	shutdown();
}

// Регистрирует действие поверх OBS только один раз. Встроенный Dock не участвует в показе окна.
void ChatController::installMenu()
{
	if (menuAction_ || stopped_)
		return;
	try {
		menuAction_ = frontend_.addDocksMenuAction(text_("Chat.Overlay.Action"));
	} catch (...) {
		menuUnavailable_ = true;
		return;
	}
	menuUnavailable_ = !menuAction_;
	if (!menuAction_)
		return;
	menuAction_->setCheckable(true);
	// Обработчик применяет намерение пользователя, а итоговая отметка берётся из HWND.
	connect(menuAction_.data(), &QAction::triggered, this, [this](bool show) {
		if (stopped_)
			return;
		if (show)
			overlay_.requestShow();
		else
			overlay_.requestHide();
		updateMenu();
	});
	updateMenu();
}

// Переключение профиля немедленно убирает содержимое прежней ленты. Переименование сохраняет UUID.
void ChatController::selectProfile(QString profileUuid)
{
	if (stopped_ || profileUuid_ == profileUuid)
		return;
	profileUuid_ = std::move(profileUuid);
	linkStatusKey_ = "";
	if (profileUuid_.isEmpty() || overlay_.isPlacing())
		overlay_.requestHide();
	overlay_.setLines({});
	applyOverlayPreferences();
	feed_.configure(profileUuid_, api::ChatTarget::fromUrl(preferences().url));
	emit profileChanged();
	emit changed();
}

// Новые чаты используют тот же пользовательский срок REST без общего срока жизни SSE.
void ChatController::setHttpTimeoutSeconds(int seconds)
{
	feed_.setHttpTimeoutSeconds(seconds);
}

// Отвергнутая ссылка не отзывается на действующем подключении.
// Результат сохранения и состояние сети публикуются независимо друг от друга.
void ChatController::connectLink(const QString &url)
{
	if (stopped_ || profileUuid_.isEmpty())
		return;
	// target хранит проверенный origin и идентификатор потока вместе с исходной ссылкой.
	auto target = api::ChatTarget::fromUrl(url.trimmed());
	if (!target) {
		linkStatusKey_ = "Chat.Link.Invalid";
		emit changed();
		return;
	}
	linkStatusKey_ = "";
	// updated содержит рабочие параметры профиля, target относится только к новой ссылке.
	auto updated = preferences();
	// oldTarget нужен для явного повтора подключения к тому же чату.
	const auto oldTarget = api::ChatTarget::fromUrl(updated.url);
	// sameTarget сравнивает только адрес Chat API и поток, а не настройки страницы браузера.
	const auto sameTarget = oldTarget && oldTarget->origin() == target->origin() &&
				oldTarget->streamId() == target->streamId();
	updated.url = target->overlayUrl().toString(QUrl::FullyEncoded);
	savePreferences(updated);
	if (preferences().url != updated.url) {
		emit changed();
		return;
	}
	if (!sameTarget)
		overlay_.setLines({});
	feed_.configure(profileUuid_, std::move(target));
	if (sameTarget)
		feed_.reconnect();
	emit linkApplied();
	emit changed();
}

// Применяет размеры, оба процента непрозрачности и интервал одной записью. Точка сохраняется при фиксации.
void ChatController::applyWindowSettings(QSize size, int backgroundOpacity, int textOpacity, int messageSpacing)
{
	if (stopped_ || profileUuid_.isEmpty())
		return;
	// updated сохраняет принятую ссылку при редактировании параметров окна.
	auto updated = preferences();
	updated.geometry.setSize(size);
	updated.backgroundOpacity = backgroundOpacity;
	updated.textOpacity = textOpacity;
	updated.messageSpacing = messageSpacing;
	savePreferences(std::move(updated));
	applyOverlayPreferences();
	emit changed();
}

// Вход в размещение работает и при скрытом оверлее. Выход сохраняет только позицию текущего профиля.
void ChatController::togglePlacement()
{
	if (!canPlace())
		return;
	if (!overlay_.isPlacing()) {
		overlay_.beginPlacement(text_("Chat.Overlay.DragHint"));
		return;
	}
	// profile сохраняет владельца новой точки, guard защищает возврат из уведомления о смене окна.
	const QString profile = profileUuid_;
	const QPointer<ChatController> guard(this);
	// position отсутствует, если пользователь зафиксировал рамку без перетаскивания.
	const auto position = overlay_.finishPlacement();
	if (!guard || stopped_ || profileUuid_ != profile || !position)
		return;
	// updated берёт действующие размеры и непрозрачность без черновика формы.
	auto updated = preferences();
	updated.geometry.moveTopLeft(*position);
	savePreferences(std::move(updated));
	emit changed();
}

// Страница может показать рамку, когда её можно также скрыть из штатного меню.
bool ChatController::canPlace() const
{
	return !stopped_ && !profileUuid_.isEmpty() && menuAction_;
}

// Показывает, что пользователь может перетащить видимую рамку.
bool ChatController::isPlacing() const
{
	return overlay_.isPlacing();
}

// Передаёт настройки вместе с реестрами профилей для безопасной записи файла чата.
void ChatController::savePreferences(ChatPreferences preferences)
{
	preferences_.store(profileUuid_, std::move(preferences), settings_.profiles().keys(),
			   settings_.savedProfileUuids(), settings_.hasSavedProfile(profileUuid_));
}

// Убирает действие до скрытия окна, чтобы вложенные события не могли его повторно открыть.
void ChatController::shutdown() noexcept
{
	if (stopped_)
		return;
	stopped_ = true;
	delete menuAction_.data();
	overlay_.requestHide();
	feed_.shutdown();
}

// Возвращает рабочую ленту без передачи владения странице.
ChatFeedController &ChatController::feed() noexcept
{
	return feed_;
}

// Не выдаёт прежний UUID во время недостоверного перехода профиля.
const QString &ChatController::profileUuid() const noexcept
{
	return profileUuid_;
}

// Отсутствие профиля или записи возвращает начальные значения формы.
ChatPreferences ChatController::preferences() const
{
	return preferences_.preferences(profileUuid_);
}

// Возвращает локальный отказ разбора ссылки, отличный от ошибки сети.
const char *ChatController::linkStatusKey() const noexcept
{
	return linkStatusKey_;
}

// Возвращает ключ локализации отказа записи или чтения настроек.
const char *ChatController::settingsStatusKey() const noexcept
{
	return preferences_.statusKey(profileUuid_);
}

// Сообщает об отсутствии штатного меню либо возвращает причину отказа окна.
QString ChatController::overlayStatusKey() const
{
	return menuUnavailable_ ? QStringLiteral("Chat.Overlay.MenuUnavailable") : overlay_.statusKey();
}

// Отражает действительное состояние окна, в том числе если защита запретила показ.
void ChatController::updateMenu()
{
	if (menuAction_)
		menuAction_->setChecked(overlay_.isVisible());
}

// Окно получает только видимый хвост в исходном порядке, остальную историю удерживает лента.
void ChatController::projectMessages()
{
	if (stopped_)
		return;
	// messages заимствует историю в пределах одного вызова, lines собирает копию для окна.
	const auto &messages = feed_.messages();
	QList<ChatOverlayLine> lines;
	// count определяет число последних строк. first и message указывают в тот же неизменный хвост.
	const auto count = std::min(messages.size(), MaxOverlayLines);
	const auto first = messages.cend() - static_cast<std::ptrdiff_t>(count);
	lines.reserve(static_cast<qsizetype>(count));
	for (auto message = first; message != messages.cend(); ++message)
		lines.push_back({message->effectiveProvider(), message->author, message->text});
	overlay_.setLines(std::move(lines));
}

// Передаёт принятые значения и скрытому окну, чтобы оно открылось с нужными параметрами.
void ChatController::applyOverlayPreferences()
{
	// applied берёт только текущие значения профиля, без промежуточного ввода формы.
	const auto applied = preferences();
	overlay_.setSettings(applied.geometry, applied.backgroundOpacity, applied.textOpacity, applied.messageSpacing);
}

} // namespace gost
