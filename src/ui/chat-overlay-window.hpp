#pragma once

#include <QList>
#include <QObject>
#include <QRect>
#include <QString>

#include <memory>
#include <optional>

class QEvent;
class QImage;
class QPalette;
class QScreen;

namespace gost {

// Содержит данные одной строки для отрисовки в игровом окне.
struct ChatOverlayLine {
	// Код площадки для выбора значка, включая имитируемую площадку тестового сообщения.
	QString provider;
	// Отображаемое имя отправителя сообщения.
	QString author;
	// Текст сообщения в том виде, в котором его передала модель чата.
	QString text;
};

// Рисует в ARGB-буфер окно в палитре OBS. Проценты фона и сообщений применяются к разным слоям.
// messageSpacing задаёт интервал между записями в логических пикселях до масштабирования.
// Наличие placementHint добавляет заголовок и рамку размещения даже при пустой ленте.
bool paintChatOverlayFrame(QImage &image, qreal scale, const QList<ChatOverlayLine> &lines, const QPalette &palette,
			   int backgroundOpacity, int textOpacity, int messageSpacing,
			   const std::optional<QString> &placementHint = {});

// Показывает последние сообщения в самостоятельном окне Windows. Все методы, включая
// уничтожение, вызываются в GUI-потоке. Qt рисует кадры, а Windows показывает и защищает окно.
class ChatOverlayWindow final : public QObject {
	Q_OBJECT

public:
	// Создаёт скрытый объект. parent может владеть им по обычным правилам QObject.
	explicit ChatOverlayWindow(QObject *parent = nullptr);
	// Синхронно закрывает HWND и освобождает его класс и память кадров.
	~ChatOverlayWindow() override;

	// Сохраняет геометрию, проценты фона и текста и интервал в логических пикселях. Обновляет видимый кадр.
	void setSettings(QRect logicalGeometry, int backgroundOpacity, int textOpacity, int messageSpacing);
	// Заменяет проекцию ленты в серверном порядке. Пустой список немедленно убирает
	// старые пиксели из видимого окна или закрывает его, если обновление не удалось.
	void setLines(QList<ChatOverlayLine> lines);
	// Проверяет фактическое состояние показа HWND, в том числе при прозрачном кадре.
	bool isVisible() const;
	// Возвращает ключ причины отказа. Пустая строка означает штатное состояние.
	QString statusKey() const;
	// Показывает защищённое окно без активации. Если подготовка или проверка защиты
	// завершилась ошибкой, закрывает окно и сообщает об отказе через stateChanged().
	void requestShow();
	// Закрывает окно и освобождает его ресурсы. Следующий показ заново проверит защиту.
	void requestHide();
	// Показывает защищённую рамку с подсказкой и разрешает перетаскивание.
	void beginPlacement(QString hint);
	// Убирает рамку, возвращает пропуск ввода и сообщает новую точку для записи в профиль.
	std::optional<QPoint> finishPlacement();
	// Проверяет, показана ли рамка для перетаскивания в текущем окне.
	bool isPlacing() const;

signals:
	// Предлагает владельцу перечитать фактическую видимость и причину отказа.
	void stateChanged();

protected:
	// Перерисовывает оверлей после смены палитры OBS.
	bool eventFilter(QObject *watched, QEvent *event) override;

private:
	// Владеет ресурсами Win32 одного показа. Определение оставляет Win32-типы внутри реализации.
	struct NativeWindow;

	// Подключает наблюдение за рабочей областью и масштабом нового экрана.
	void observeScreen(QScreen *screen);
	// Перерисовывает существующее видимое окно в актуальной рабочей области.
	void refreshVisible();
	// Создаёт защищённый HWND с подходящим стилем до публикации текста или рамки.
	void showProtected(std::optional<QString> placementHint);
	// Немедленно освобождает нативные ресурсы и публикует ключ ошибки key.
	void fail(const QString &key);

	// Ресурсы текущего показа. Пока указатель пуст, объект не имеет нативного окна.
	std::unique_ptr<NativeWindow> native_;
	// Последняя геометрия из настроек без поправок для текущих экранов.
	QRect logicalGeometry_{0, 0, 480, 320};
	// backgroundOpacity_ задаёт непрозрачность подложки в процентах.
	int backgroundOpacity_ = 100;
	// textOpacity_ задаёт непрозрачность букв сообщений в процентах.
	int textOpacity_ = 100;
	// messageSpacing_ задаёт расстояние между сообщениями до пересчёта в физические пиксели.
	int messageSpacing_;
	// Актуальная проекция ленты. При закрытом окне сохраняется для следующего показа.
	QList<ChatOverlayLine> lines_;
	// Ключ последней ошибки показа или обновления, пока пользователь снова не покажет окно.
	QString statusKey_;
};

} // namespace gost
