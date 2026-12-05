#pragma once

#include "core/chat-feed-controller.hpp"
#include "core/chat-preferences-store.hpp"
#include "ui/chat-overlay-window.hpp"
#include "ui/text-lookup.hpp"

#include <QPointer>
#include <QSize>

class QAction;

namespace gost {

class Frontend;
class SettingsStore;

// Связывает отдельную ленту, сохранённый профиль, нативное окно и пункт меню OBS в GUI-потоке.
class ChatController final : public QObject {
	Q_OBJECT

public:
	// Заимствует Frontend и SettingsStore до завершения Runtime. settingsFile задаёт каталог настроек чата.
	ChatController(Frontend &frontend, SettingsStore &settings, const QString &settingsFile, TextLookup text);
	// Снимает принадлежащий чату пункт меню и прекращает его сетевую и оконную работу.
	~ChatController() override;

	// Добавляет самостоятельное действие в штатное меню док-панелей. Ошибка ограничена оверлеем.
	void installMenu();
	// Применяет подтверждённый UUID либо отзывает контекст по пустому значению.
	void selectProfile(QString profileUuid);
	// Передаёт срок обычных REST-запросов чату. У SSE действуют собственные таймеры.
	void setHttpTimeoutSeconds(int seconds);
	// Проверяет новую ссылку, сохраняет принятый адрес и начинает сетевое наблюдение.
	void connectLink(const QString &url);
	// Применяет размеры, непрозрачность и интервал в логических пикселях, сохраняя положение.
	void applyWindowSettings(QSize size, int backgroundOpacity, int textOpacity, int messageSpacing);
	// Показывает рамку для мыши или фиксирует её положение и возвращает игровой режим.
	void togglePlacement();
	// Разрешает размещение только для профиля с доступным действием показа и скрытия.
	bool canPlace() const;
	// Возвращает текущий подтверждённый режим для подписи кнопки на странице «Чаты».
	bool isPlacing() const;
	// Синхронно снимает действие меню, окно, запросы и разбор снимка до конца работы плагина.
	void shutdown() noexcept;

	// Возвращает владельца одной наблюдаемой ленты для страницы «Чаты».
	ChatFeedController &feed() noexcept;
	// Возвращает подтверждённый UUID либо пустую строку во время выбора профиля OBS.
	const QString &profileUuid() const noexcept;
	// Возвращает текущие применённые предпочтения. Черновики формы в них не входят.
	ChatPreferences preferences() const;
	// Возвращает ключ ошибки ввода ссылки либо пустую строку.
	const char *linkStatusKey() const noexcept;
	// Возвращает ключ ошибки сохранения предпочтений чата либо пустую строку.
	const char *settingsStatusKey() const noexcept;
	// Возвращает причину недоступности пункта или показа окна, если она известна.
	QString overlayStatusKey() const;

signals:
	// Просит страницу перечитать сообщения о подключении, сохранении и состоянии окна.
	void changed();
	// Переводит форму на новый профиль и восстанавливает его сохранённые значения.
	void profileChanged();
	// Сообщает о применении новой ссылки без замены черновика геометрии.
	void linkApplied();

private:
	// Отражает наблюдаемую видимость окна в отметке пункта без повторного вызова действия.
	void updateMenu();
	// Передаёт окну последние сообщения и их локализованные метки площадок.
	void projectMessages();
	// Передаёт окну геометрию, непрозрачность фона и текста и интервал из применённых предпочтений.
	void applyOverlayPreferences();
	// Сохраняет принятые значения с проверкой текущей и записанной пары профиля.
	void savePreferences(ChatPreferences preferences);

	// frontend_ и settings_ заимствованы до остановки Runtime.
	Frontend &frontend_;
	SettingsStore &settings_;
	// text_ переводит название действия и метки площадок.
	TextLookup text_;
	// preferences_ хранит параметры чата отдельно от прежнего файла настроек медиаплагина.
	ChatPreferencesStore preferences_;
	// feed_ принимает команды и наблюдает сообщения выбранного чата.
	ChatFeedController feed_;
	// overlay_ владеет отдельным HWND и данными текущего видимого кадра.
	ChatOverlayWindow overlay_;
	// menuAction_ наблюдает принадлежащее меню действие до явного удаления или закрытия OBS.
	QPointer<QAction> menuAction_;
	// profileUuid_ относится только к текущему подтверждённому профилю OBS.
	QString profileUuid_;
	// linkStatusKey_ сообщает об ошибке явной попытки подключить черновик ссылки.
	const char *linkStatusKey_ = "";
	// menuUnavailable_ отмечает несовместимую структуру меню OBS.
	bool menuUnavailable_ = false;
	// stopped_ запрещает действия после начала завершения Runtime.
	bool stopped_ = false;
};

} // namespace gost
