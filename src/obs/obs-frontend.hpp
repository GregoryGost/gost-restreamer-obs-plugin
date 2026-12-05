#pragma once

#include "frontend.hpp"

#include <obs-frontend-api.h>

#include <QByteArray>

#include <atomic>
#include <memory>
#include <vector>

namespace gost {

/**
 * Реализует Frontend для OBS 33 через публичные Frontend/libobs API.
 * Адаптер хранит контексты горячих клавиш, состояние подписок и слабую ссылку на штатный output.
 * Сильная ссылка на выход действует только на время выборки и освобождается функцией OBS.
 * Вызовы владельца выполняются в GUI-потоке. Главное окно и видеоподсистема принадлежат OBS.
 *
 * Обработчики video_reset и reconnect_success меняют только атомарные поколения.
 * До конца EXIT владелец снимает регистрации клавиш до удаления их получателей, отключает основной
 * обработчик и освобождает статистику. Деструктор повторяет очистку без повторных вызовов OBS.
 */
class OBSFrontend final : public Frontend {
public:
	// Повторяет безопасную очистку горячих клавиш и подписок статистики при уничтожении адаптера.
	~OBSFrontend() override;
	// Возвращает заимствованный указатель на главное окно OBS.
	QWidget *mainWindow() const override;
	// Добавляет title через Frontend API и возвращает QAction меню OBS без передачи владения.
	QAction *addToolsMenuAction(const QString &title) override;
	// Создаёт переключатель оверлея в штатном верхнем меню «Док-панели», если оно доступно.
	QAction *addDocksMenuAction(const QString &title) override;
	// Регистрирует виджет как Dock id/title; при успехе владение получает OBS.
	bool addDock(const char *id, const QString &title, QWidget *widget) override;
	// Удаляет Dock id через Frontend API вместе с его виджетом.
	void removeDock(const char *id) override;
	// Сохраняет callback/cookie и регистрирует единственный переходник событий OBS.
	void addEventCallback(EventCallback callback, void *cookie) override;
	// Снимает переходник только при совпадении ранее сохранённых callback/cookie.
	void removeEventCallback(EventCallback callback, void *cookie) override;
	// Регистрирует горячую клавишу и передаёт нажатия action через очередь получателя receiver.
	bool addHotkey(const char *name, const QString &description, QObject *receiver,
		       std::function<void()> action) override;
	// Перечитывает назначения из текущего профиля. Пустое назначение очищает прежнюю комбинацию.
	void loadHotkeyBindings() override;
	// Снимает регистрации до освобождения переданных OBS контекстов и получателей Qt.
	void removeHotkeys() noexcept override;
	// Возвращает копию имени текущего профиля и освобождает строку Frontend API.
	QString currentProfile() const override;
	// Возвращает копию каталога текущего профиля и освобождает строку Frontend API.
	QString currentProfilePath() const override;
	// Копирует список имён профилей и освобождает массив Frontend API.
	QStringList profiles() const override;
	// Читает штатный флаг активности без изменения streaming output.
	bool streamingActive() const override;
	// Возвращает собственные флаги; сильная ссылка штатного output освобождается до возврата.
	StreamingState streamingState() const override;
	// Вызывает только штатный obs_frontend_streaming_stop; завершение наблюдает OBSController.
	void requestStreamingStop() override;
	// Лениво подключает сигналы и возвращает независимую копию выборки. Сетевые счётчики выдаёт
	// только для активного rtmp_output вне переподключения и без смены поколения во время чтения.
	ObsStatisticsSample readStatistics() noexcept override;
	// Отключает сигналы до освобождения слабой ссылки; повтор без активных подписок безопасен.
	void releaseStatistics() noexcept override;

private:
	// Запись хранит контекст одной горячей клавиши до синхронного снятия регистрации OBS.
	struct Hotkey {
		// name — постоянный ключ OBS, по которому профиль хранит назначения.
		QByteArray name;
		// receiver получает отложенные нажатия и живёт до removeHotkeys.
		QObject *receiver = nullptr;
		// action вызывает команду плагина в потоке receiver.
		std::function<void()> action;
		// id нужен для загрузки назначений и снятия регистрации; до успеха он недействителен.
		obs_hotkey_id id = OBS_INVALID_HOTKEY_ID;
	};
	// При нажатии копирует действие из cookie в очередь Qt, чтобы не запускать UI внутри libobs.
	static void onHotkey(void *cookie, obs_hotkey_id id, obs_hotkey_t *key, bool pressed) noexcept;

	// hotkeys_ владеет записями по стабильным адресам, которые libobs заимствует как cookie.
	std::vector<std::unique_ptr<Hotkey>> hotkeys_;

	// Преобразует поддерживаемое событие OBS и передаёт его callback_ с cookie_.
	static void onEvent(obs_frontend_event event, void *cookie) noexcept;
	// Увеличивает поколение видео адаптера cookie после сигнала video_reset; data не используется.
	static void onVideoReset(void *cookie, calldata_t *data) noexcept;
	// Увеличивает поколение выхода адаптера cookie после reconnect_success; data не используется.
	static void onOutputReconnect(void *cookie, calldata_t *data) noexcept;
	// Обработчик output удерживается signal_handler_connect_ref и может пережить сам output; signal_handler_disconnect обязателен
	// до освобождения состояния, на которое указывает cookie.
	void releaseOutputStatistics() noexcept;

	// Заимствованный обработчик получателя; nullptr означает отсутствие подписки Frontend.
	EventCallback callback_ = nullptr;
	// Заимствованный контекст callback_, действующий до removeEventCallback.
	void *cookie_ = nullptr;
	// Обработчик глобальных сигналов видео, пока подключён video_reset.
	signal_handler_t *videoSignals_ = nullptr;
	// Обработчик сигналов текущего выхода; connect_ref удерживает его до disconnect.
	signal_handler_t *outputSignals_ = nullptr;
	// videoIdentity_ различает поколения видеоподсистемы; обработчик video_reset меняет его без обращения к Qt.
	std::atomic<quint64> videoIdentity_ = 1;
	// Слабая ссылка сохраняет идентичность выхода между выборками, не удерживая работающий выход.
	std::unique_ptr<obs_weak_output_t, decltype(&obs_weak_output_release)> output_{nullptr,
										       &obs_weak_output_release};
	// Поколение выхода меняется при замене объекта и восстановлении подключения.
	std::atomic<quint64> outputIdentity_ = 0;
};

} // namespace gost
