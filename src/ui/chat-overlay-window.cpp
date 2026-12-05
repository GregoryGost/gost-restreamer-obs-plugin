#include "chat-overlay-window.hpp"

#include "core/chat-preferences-store.hpp"

#include <QEvent>
#include <QFont>
#include <QGuiApplication>
#include <QImage>
#include <QPainter>
#include <QPainterPath>
#include <QPalette>
#include <QScreen>
#include <QSizeF>
#include <QTextLayout>
#include <QTextOption>
#include <qt_windows.h>

#include <dwmapi.h>
#include <windowsx.h>

#include <algorithm>
#include <cmath>
#include <optional>
#include <utility>

namespace gost {
namespace {

// Имя локального Win32-класса этого окна. Его регистрирует и снимает тот же экземпляр.
constexpr wchar_t WindowClassName[] = L"GOSTRestreamerChatOverlay";
// Первая сборка Windows, поддерживающая исключение окна вместо пустого прямоугольника.
constexpr DWORD FirstCaptureExclusionBuild = 19041;
// Максимальные размеры DIB в физических пикселях. Ограничение площади действует дополнительно.
constexpr int MaximumSurfaceWidth = 3840;
constexpr int MaximumSurfaceHeight = 2160;
// Максимум 16 МиБ пикселей на рабочую 32-битную поверхность.
constexpr int MaximumSurfacePixels = 4 * 1024 * 1024;
// Верхняя граница числа сообщений, раскладываемых за один кадр.
constexpr int MaximumPaintedMessages = 48;
// MaximumAuthorLength ограничивает имя автора, MaximumMessageLength — тело сообщения.
// Единица измерения — кодовая единица UTF-16.
constexpr qsizetype MaximumAuthorLength = 256;
constexpr qsizetype MaximumMessageLength = 4096;

// Содержит прямоугольник Win32 в физических пикселях и масштаб текста для этого экрана.
struct OverlayPlacement {
	// Положение и размер окна после ограничения рабочей областью.
	QRect pixels;
	// Точка для повторного открытия этого окна в логических координатах профиля.
	QPoint logicalTopLeft;
	// Число физических пикселей на одну логическую единицу Qt.
	qreal scale;
};

// Сопоставляет физическую точку перетаскивания с экраном Qt по началу нативного монитора.
const QScreen *screenForPixels(QPoint position)
{
	// monitor выбирается даже на границе экранов, когда курсор утащил край окна за рабочую область.
	const HMONITOR monitor = MonitorFromPoint(POINT{position.x(), position.y()}, MONITOR_DEFAULTTONEAREST);
	// info получает физическое начало экрана, вокруг которого Qt масштабирует его размеры.
	MONITORINFO info{};
	info.cbSize = sizeof(info);
	if (!monitor || !GetMonitorInfoW(monitor, &info))
		return nullptr;
	// screens содержит текущие представления Qt. screen — очередной кандидат с тем же началом.
	const auto screens = QGuiApplication::screens();
	for (const QScreen *screen : screens) {
		if (screen->geometry().topLeft() == QPoint(info.rcMonitor.left, info.rcMonitor.top))
			return screen;
	}
	return nullptr;
}

// Проверяет сборку Windows через RtlGetVersion из уже загруженной ntdll.
// Версия нужна отдельно от Set/GetWindowDisplayAffinity из-за поведения старых сборок.
bool supportsCaptureExclusion()
{
	// ntdll заимствовано у процесса OBS. Счётчик загрузки модуля не меняется.
	const HMODULE ntdll = GetModuleHandleW(L"ntdll.dll");
	if (!ntdll) {
		return false;
	}

	// VersionReader описывает соглашение вызова и буфер версии для RtlGetVersion.
	using VersionReader = LONG(WINAPI *)(OSVERSIONINFOW *);
	// readVersion заполнит номер сборки без ограничений манифеста GetVersionEx.
	const auto readVersion = reinterpret_cast<VersionReader>(
		reinterpret_cast<QFunctionPointer>(GetProcAddress(ntdll, "RtlGetVersion")));
	// version получает фактическую версию системы. Номер проверяется только после успешного вызова.
	OSVERSIONINFOW version{};
	version.dwOSVersionInfoSize = sizeof(version);
	if (!readVersion || readVersion(&version) != 0) {
		return false;
	}
	if (version.dwMajorVersion != 10) {
		return version.dwMajorVersion > 10;
	}
	return version.dwMinorVersion > 0 || version.dwBuildNumber >= FirstCaptureExclusionBuild;
}

// Выбирает экран по последней точке перетаскивания или по сохранённой геометрии.
// Ограничивает размеры DIB, помещает окно в рабочую область и вычисляет точку для сохранения.
std::optional<OverlayPlacement> placeOverlay(const QRect &requested, std::optional<QPoint> dragPosition = {})
{
	// screen задаёт масштаб и рабочую область для физической или логической точки соответственно.
	const QScreen *screen = dragPosition ? screenForPixels(*dragPosition)
					     : QGuiApplication::screenAt(requested.topLeft());
	if (!screen) {
		screen = QGuiApplication::primaryScreen();
	}
	if (!screen) {
		return std::nullopt;
	}

	// origin остаётся в координатах рабочего стола Windows: Qt масштабирует размер экрана вокруг этой точки.
	const QPoint origin = screen->geometry().topLeft();
	// monitor — нативный экран, которому соответствует origin.
	const HMONITOR monitor = MonitorFromPoint(POINT{origin.x(), origin.y()}, MONITOR_DEFAULTTONULL);
	// info получает физическую рабочую область, включая отрицательные координаты соседних экранов.
	MONITORINFO info{};
	info.cbSize = sizeof(info);
	if (!monitor || !GetMonitorInfoW(monitor, &info)) {
		return std::nullopt;
	}

	// work — доступная часть экрана, уже без панели задач. right и bottom Win32 исключают крайнюю границу.
	const QRect work(static_cast<int>(info.rcWork.left), static_cast<int>(info.rcWork.top),
			 static_cast<int>(info.rcWork.right - info.rcWork.left),
			 static_cast<int>(info.rcWork.bottom - info.rcWork.top));
	// scale переводит логические размеры и смещения в физические пиксели.
	const qreal scale = screen->devicePixelRatio();
	if (work.isEmpty() || !std::isfinite(scale) || scale <= 0) {
		return std::nullopt;
	}

	// width ограничена шириной рабочей области и максимальной шириной DIB.
	const int width =
		qRound(std::clamp(requested.width() * scale, 1.0, qreal(std::min(work.width(), MaximumSurfaceWidth))));
	// height ограничена высотой экрана, высотой DIB и оставшимся бюджетом пикселей при этой ширине.
	const int height = qRound(
		std::clamp(requested.height() * scale, 1.0,
			   qreal(std::min({work.height(), MaximumSurfaceHeight, MaximumSurfacePixels / width}))));
	// x и y — физические координаты левого верхнего угла. Ограничение до округления
	// оставляет окно на рабочем столе при восстановлении точки с другого экрана.
	// desiredX и desiredY принимают пиксели без повторного масштабирования, если окно двигалось мышью.
	const qreal desiredX = dragPosition ? dragPosition->x()
					    : origin.x() + (qreal(requested.x()) - origin.x()) * scale;
	const qreal desiredY = dragPosition ? dragPosition->y()
					    : origin.y() + (qreal(requested.y()) - origin.y()) * scale;
	const int x = qRound(std::clamp(desiredX, qreal(work.left()), qreal(work.right() - width + 1)));
	const int y = qRound(std::clamp(desiredY, qreal(work.top()), qreal(work.bottom() - height + 1)));
	// logical возвращает ограниченную точку в том же пространстве, где хранится requested.
	const QPoint logical(origin.x() + qRound((x - origin.x()) / scale),
			     origin.y() + qRound((y - origin.y()) / scale));
	return OverlayPlacement{QRect(x, y, width, height), logical, scale};
}

// Ограничивает вход для раскладки текста. Если пришлось сократить строку,
// добавляет многоточие и оставляет только целые суррогатные пары UTF-16.
QString boundedText(const QString &text, qsizetype limit)
{
	if (text.size() <= limit) {
		return text;
	}
	// length оставляет место для многоточия и отступает ещё на символ при разрыве пары.
	const qsizetype length = text.at(limit - 2).isHighSurrogate() ? limit - 2 : limit - 1;
	return text.left(length) + QChar(0x2026);
}

// Возвращает один раз декодированный значок из ресурсов плагина по коду площадки.
// Неизвестный код или недоступный ресурс оставляет строку без значка.
const QImage &providerIcon(const QString &provider)
{
	// youtube, twitch и vkVideoLive содержат прозрачные копии значков HTTP-оверлея.
	static const QImage youtube(QStringLiteral(":/gost-restreamer/chat/provider-youtube.png"));
	static const QImage twitch(QStringLiteral(":/gost-restreamer/chat/provider-twitch.png"));
	static const QImage vkVideoLive(QStringLiteral(":/gost-restreamer/chat/provider-vk-video-live.png"));
	// missing используется для площадок, которым не соответствует встроенный файл.
	static const QImage missing;
	if (provider == QStringLiteral("youtube"))
		return youtube;
	if (provider == QStringLiteral("twitch"))
		return twitch;
	if (provider == QStringLiteral("vk_video_live"))
		return vkVideoLive;
	return missing;
}

// Размещает строки layout по ширине width. Возвращает занятую высоту в пикселях,
// ограниченную heightLimit, чтобы частично видимая строка не вытесняла соседний блок.
qreal layoutText(QTextLayout &layout, const QTextOption &wrap, qreal width, qreal heightLimit)
{
	if (layout.text().isEmpty() || heightLimit <= 0)
		return 0;

	layout.setTextOption(wrap);
	layout.beginLayout();
	// height накапливает полные высоты строк для расстановки их начал.
	qreal height = 0;
	while (height < heightLimit) {
		// wrapped получает следующую строку из ещё не размещённой части текста.
		QTextLine wrapped = layout.createLine();
		if (!wrapped.isValid())
			break;
		wrapped.setLineWidth(width);
		wrapped.setPosition(QPointF(0, height));
		height += wrapped.height();
	}
	layout.endLayout();
	return std::min(height, heightLimit);
}

} // namespace

// Рисует подложку отдельно от текста и значков, чтобы регуляторы действовали независимо.
// messageSpacing отделяет целые записи, сохраняя поля окна и переносы внутри сообщений.
// В режиме размещения шапка и рамка используют палитру OBS и остаются видимыми с пустой лентой.
bool paintChatOverlayFrame(QImage &image, qreal scale, const QList<ChatOverlayLine> &lines, const QPalette &palette,
			   int backgroundOpacity, int textOpacity, int messageSpacing,
			   const std::optional<QString> &placementHint)
{
	image.fill(Qt::transparent);
	if (lines.isEmpty() && !placementHint) {
		return true;
	}

	// padding задаёт единый внутренний отступ окна. width остаётся для переноса сообщений.
	const qreal padding = std::clamp(8.0 * scale, 2.0, 40.0);
	const qreal width = image.width() - 2 * padding;
	// spacing учитывает масштаб монитора только при размещении соседних записей.
	const qreal spacing = messageSpacing * scale;

	// painter пишет только в память текущего кадра, которую затем получает UpdateLayeredWindow.
	QPainter painter(&image);
	if (!painter.isActive()) {
		return false;
	}
	painter.setRenderHints(QPainter::Antialiasing | QPainter::TextAntialiasing | QPainter::SmoothPixmapTransform);

	// bounds — внешняя граница. radius соответствует карточкам плагина с учётом масштаба монитора.
	const QRectF bounds(image.rect());
	const qreal radius = std::min({6.0 * scale, bounds.width() / 2, bounds.height() / 2});
	// silhouette удерживает подложку и заголовок внутри скруглённых углов.
	QPainterPath silhouette;
	silhouette.addRoundedRect(bounds, radius, radius);
	// background и ink берут цвета из одной темы с независимой альфой в диапазоне байта.
	QColor background = palette.color(QPalette::Window);
	QColor ink = palette.color(QPalette::WindowText);
	background.setAlpha((backgroundOpacity * 255 + 50) / 100);
	ink.setAlpha((textOpacity * 255 + 50) / 100);
	painter.fillPath(silhouette, background);

	// font задаёт обычное начертание шрифта OBS для сообщения, authorFont выделяет имя и подсказку.
	QFont font = QGuiApplication::font();
	font.setPixelSize(qRound(std::clamp(16.0 * scale, 10.0, 72.0)));
	font.setWeight(QFont::Normal);
	QFont authorFont = font;
	authorFont.setBold(true);
	// titleHeight занимает отдельную верхнюю полосу только во время размещения.
	const qreal titleHeight = placementHint ? std::min(bounds.height(), font.pixelSize() + 2 * padding) : 0;
	if (placementHint) {
		// border отделяет шапку от содержимого и очерчивает видимую область перетаскивания.
		const QColor border = palette.color(QPalette::Mid);
		painter.save();
		painter.setClipPath(silhouette);
		painter.fillRect(QRectF(0, 0, bounds.width(), titleHeight), palette.color(QPalette::Button));
		painter.setPen(border);
		painter.drawLine(QPointF(0, titleHeight - 0.5), QPointF(bounds.width(), titleHeight - 0.5));
		painter.setFont(authorFont);
		painter.setPen(palette.color(QPalette::ButtonText));
		painter.drawText(QRectF(padding, 0, width, titleHeight),
				 Qt::AlignLeft | Qt::AlignVCenter | Qt::TextSingleLine, *placementHint);
		painter.restore();
		painter.setPen(border);
		painter.setBrush(Qt::NoBrush);
		painter.drawRoundedRect(bounds.adjusted(0.5, 0.5, -0.5, -0.5), radius, radius);
	}
	// topLimit и bottom ограничивают текст после вычета заголовка и внутренних полей.
	const qreal topLimit = titleHeight + padding;
	qreal bottom = bounds.height() - padding;
	if (width < 1 || bottom <= topLimit)
		return true;

	// iconSide и iconGap ограничивают колонку значка, оставляя место тексту на узком экране.
	const qreal iconSide = std::min(font.pixelSize() * 1.3, width / 3);
	const qreal iconGap = std::min(padding / 2, width / 6);
	painter.setPen(ink);
	// wrap разрешает перенос даже для длинного URL или последовательности без пробелов.
	QTextOption wrap;
	wrap.setWrapMode(QTextOption::WrapAtWordBoundaryOrAnywhere);
	// count ограничивает число раскладок даже на высоком экране.
	const qsizetype count = std::min<qsizetype>(MaximumPaintedMessages, lines.size());

	// offset отсчитывает сообщения от конца серверной последовательности.
	for (qsizetype offset = 0; offset < count && bottom > topLimit; ++offset) {
		// line содержит очередное более старое сообщение.
		const auto &line = lines.at(lines.size() - 1 - offset);
		// icon выбирается по коду площадки, authorOffset оставляет место значку только в заголовке.
		const QImage &icon = providerIcon(line.provider);
		const qreal authorOffset = icon.isNull() ? 0 : iconSide + iconGap;
		// remaining — доступная высота. headerLimit оставляет место телу даже при длинном имени.
		const qreal remaining = bottom - topLimit;
		const qreal headerLimit = std::min(remaining, bounds.height() / 2);
		// authorLayout и authorHeight описывают жирное имя и высоту его видимой части.
		QTextLayout authorLayout(boundedText(line.author, MaximumAuthorLength), authorFont);
		const qreal authorHeight = layoutText(authorLayout, wrap, width - authorOffset, headerLimit);
		// headerHeight включает значок, даже когда имя пустое.
		const qreal headerHeight =
			std::min(headerLimit, std::max(authorHeight, icon.isNull() ? 0.0 : iconSide));

		// message сохраняет пробелы. LF, CRLF и CR становятся обязательными переносами для QTextLayout.
		QString message = boundedText(line.text, MaximumMessageLength);
		message.replace(QStringLiteral("\r\n"), QStringLiteral("\n"));
		message.replace(QLatin1Char('\r'), QChar::LineSeparator);
		message.replace(QLatin1Char('\n'), QChar::LineSeparator);
		// messageLayout и messageHeight размещают тело под именем на всю ширину между полями окна.
		QTextLayout messageLayout(message, font);
		const qreal messageHeight = layoutText(messageLayout, wrap, width, remaining - headerHeight);

		// top привязывает всю запись к низу оставшейся области, оставляя первую строку заголовка видимой.
		const qreal top = std::max(topLimit, bottom - headerHeight - messageHeight);
		painter.save();
		painter.setClipRect(QRectF(padding, top, width, headerHeight));
		if (authorHeight > 0)
			authorLayout.draw(&painter, QPointF(padding + authorOffset, top));
		if (!icon.isNull()) {
			// firstLineHeight — высота первой строки имени. firstHeight вмещает её вместе со значком.
			const qreal firstLineHeight = authorHeight > 0 ? authorLayout.lineAt(0).height() : 0;
			const qreal firstHeight = std::min(headerHeight, std::max(iconSide, firstLineHeight));
			// side ограничивает размер логотипа, когда рамка обрезает заголовок по высоте.
			const qreal side = std::min(iconSide, firstHeight);
			// fitted сохраняет пропорции логотипа, а position центрирует его рядом с автором.
			QSizeF fitted(icon.size());
			fitted.scale(side, side, Qt::KeepAspectRatio);
			const QPointF position(padding + (iconSide - fitted.width()) / 2,
					       top + (firstHeight - fitted.height()) / 2);
			painter.setOpacity(textOpacity / 100.0);
			painter.drawImage(QRectF(position, fitted), icon);
			painter.setOpacity(1);
		}
		if (messageHeight > 0) {
			painter.setClipRect(QRectF(padding, top + headerHeight, width, messageHeight));
			messageLayout.draw(&painter, QPointF(padding, top + headerHeight));
		}
		painter.restore();
		bottom = top - spacing;
	}
	return true;
}

// Владеет локальным классом Win32, независимым HWND и DIB в контексте памяти GDI.
// Пока размер кадра прежний, память используется повторно в GUI-потоке.
struct ChatOverlayWindow::NativeWindow {
	// Режим ввода привязан к одному HWND. Наличие hint означает видимую рамку и обработку мыши.
	explicit NativeWindow(std::optional<QString> hint) : placementHint(std::move(hint)) {}

	// Уничтожает HWND до снятия класса, затем освобождает память кадра.
	~NativeWindow()
	{
		if (window) {
			stopDragging();
			ShowWindow(window, SW_HIDE);
			DestroyWindow(window);
		}
		if (classRegistered) {
			UnregisterClassW(WindowClassName, module);
		}
		releaseSurface();
	}

	// Привязывает экземпляр при WM_NCCREATE. Игровое окно пропускает ввод, рамка принимает
	// обычный клик и перемещается без запуска вложенного системного цикла.
	static LRESULT CALLBACK windowProcedure(HWND hwnd, UINT message, WPARAM wParam, LPARAM lParam)
	{
		if (message == WM_NCCREATE) {
			// creation содержит указатель на объект, переданный CreateWindowExW.
			const auto *creation = reinterpret_cast<const CREATESTRUCTW *>(lParam);
			// ownerAddress используется оконной процедурой до завершения уничтожения HWND.
			const auto ownerAddress = reinterpret_cast<LONG_PTR>(creation->lpCreateParams);
			SetWindowLongPtrW(hwnd, GWLP_USERDATA, ownerAddress);
			if (GetWindowLongPtrW(hwnd, GWLP_USERDATA) != ownerAddress)
				return FALSE;
		}
		// state живёт от создания HWND до возврата из DestroyWindow.
		auto *state = reinterpret_cast<NativeWindow *>(GetWindowLongPtrW(hwnd, GWLP_USERDATA));
		if (!state)
			return DefWindowProcW(hwnd, message, wParam, lParam);

		switch (message) {
		case WM_NCHITTEST:
			return state->placementHint ? HTCLIENT : HTTRANSPARENT;
		case WM_MOUSEACTIVATE:
			return state->placementHint ? MA_ACTIVATE : MA_NOACTIVATE;
		case WM_LBUTTONDOWN:
			if (state->placementHint)
				state->startDragging(lParam);
			return 0;
		case WM_MOUSEMOVE:
			if (wParam & MK_LBUTTON)
				state->moveDragging(lParam);
			return 0;
		case WM_LBUTTONUP:
			state->moveDragging(lParam);
			state->stopDragging();
			return 0;
		case WM_CANCELMODE:
			state->stopDragging();
			return 0;
		case WM_CAPTURECHANGED:
			state->dragOffset.reset();
			return 0;
		case WM_CLOSE:
			return 0;
		default:
			return DefWindowProcW(hwnd, message, wParam, lParam);
		}
	}

	// Запоминает смещение курсора от угла HWND только после получения захвата мыши.
	void startDragging(LPARAM mousePosition)
	{
		if (!window)
			return;
		SetCapture(window);
		if (GetCapture() == window)
			dragOffset = QPoint(GET_X_LPARAM(mousePosition), GET_Y_LPARAM(mousePosition));
	}

	// Перемещает защищённое окно вслед за мышью без публикации нового кадра.
	void moveDragging(LPARAM mousePosition)
	{
		if (!dragOffset || GetCapture() != window)
			return;
		// cursor хранит точку сообщения сначала в клиентских, затем в экранных пикселях.
		POINT cursor{GET_X_LPARAM(mousePosition), GET_Y_LPARAM(mousePosition)};
		// previous позволяет отличить перетаскивание от простого нажатия на рамку.
		RECT previous{};
		if (!ClientToScreen(window, &cursor) || !GetWindowRect(window, &previous))
			return;
		// destination удерживает пиксель окна под курсором, с которого началось перетаскивание.
		const QPoint destination = QPoint(cursor.x, cursor.y) - *dragOffset;
		if (destination == QPoint(previous.left, previous.top))
			return;
		if (SetWindowPos(window, nullptr, destination.x(), destination.y(), 0, 0,
				 SWP_NOSIZE | SWP_NOZORDER | SWP_NOACTIVATE))
			dragPosition = destination;
	}

	// Отпускает только захват, принадлежащий этому HWND. Уже выбранная точка остаётся для фиксации.
	void stopDragging()
	{
		dragOffset.reset();
		if (window && GetCapture() == window)
			ReleaseCapture();
	}

	// Регистрирует класс именно для модуля плагина и создаёт скрытое верхнеуровневое окно без владельца.
	bool create()
	{
		if (!GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS |
						GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
					WindowClassName, &module)) {
			return false;
		}

		// definition связывает класс с функцией обработки сообщений в модуле плагина.
		WNDCLASSEXW definition{};
		definition.cbSize = sizeof(definition);
		definition.lpfnWndProc = &NativeWindow::windowProcedure;
		definition.hInstance = module;
		definition.lpszClassName = WindowClassName;
		if (placementHint)
			definition.hCursor = LoadCursorW(nullptr, IDC_SIZEALL);
		classRegistered = RegisterClassExW(&definition) != 0;
		if (!classRegistered) {
			return false;
		}

		// inputStyle оставляет рамку активируемой при прямом клике, а в игре пропускает ввод.
		const DWORD inputStyle = placementHint ? 0 : WS_EX_TRANSPARENT | WS_EX_NOACTIVATE;
		window = CreateWindowExW(WS_EX_LAYERED | WS_EX_TOOLWINDOW | WS_EX_TOPMOST | inputStyle, WindowClassName,
					 L"", WS_POPUP, 0, 0, 1, 1, nullptr, nullptr, module, this);
		return window != nullptr;
	}

	// Читает точное состояние affinity. WDA_MONITOR и отказ чтения не допускают публикацию кадра.
	bool hasCaptureExclusion() const
	{
		// affinity получает текущее значение только для этого HWND.
		DWORD affinity = WDA_NONE;
		return GetWindowDisplayAffinity(window, &affinity) && affinity == WDA_EXCLUDEFROMCAPTURE;
	}

	// Обновляет кадр с интервалом messageSpacing и размеры. При размещении удерживает точку под мышью.
	// До проверки защиты разрешена только первоначальная прозрачная поверхность.
	bool present(const OverlayPlacement &placement, const QList<ChatOverlayLine> &lines, int backgroundOpacity,
		     int textOpacity, int messageSpacing, bool showFrame = true)
	{
		if (!ensureSurface(placement.pixels.size())) {
			return false;
		}
		GdiFlush();
		// image заимствует память DIB на время рисования. Отрицательная biHeight в DIB
		// направляет строки сверху вниз, как ожидает QImage.
		QImage image(bits, surfaceSize.width(), surfaceSize.height(), surfaceSize.width() * 4,
			     QImage::Format_ARGB32_Premultiplied);
		// frame содержит локализованную подсказку только после подтверждения защиты Windows.
		const auto frame = showFrame ? placementHint : std::nullopt;
		if (image.isNull() || !paintChatOverlayFrame(image, placement.scale, lines, QGuiApplication::palette(),
							     backgroundOpacity, textOpacity, messageSpacing, frame)) {
			return false;
		}

		// destination задаёт новую позицию HWND в физических координатах экрана.
		POINT destination{placement.pixels.x(), placement.pixels.y()};
		// dimensions задаёт размер кадра и HWND в физических пикселях.
		SIZE dimensions{surfaceSize.width(), surfaceSize.height()};
		// source указывает на начало кадра в памяти GDI.
		POINT source{};
		// blend передаёт независимую альфу пикселей Windows без второго общего множителя.
		BLENDFUNCTION blend{AC_SRC_OVER, 0, 255, AC_SRC_ALPHA};
		return UpdateLayeredWindow(window, nullptr, dragOffset ? nullptr : &destination, &dimensions, dc,
					   &source, 0, &blend, ULW_ALPHA);
	}

	// Возвращает поверхность нужного размера. При ошибке создания освобождает частичные ресурсы.
	bool ensureSurface(QSize size)
	{
		if (bits && surfaceSize == size) {
			return true;
		}
		releaseSurface();
		dc = CreateCompatibleDC(nullptr);
		if (!dc) {
			return false;
		}

		// format описывает 32-битный DIB с началом координат в верхнем левом углу.
		BITMAPINFO format{};
		format.bmiHeader.biSize = sizeof(format.bmiHeader);
		format.bmiHeader.biWidth = size.width();
		format.bmiHeader.biHeight = -size.height();
		format.bmiHeader.biPlanes = 1;
		format.bmiHeader.biBitCount = 32;
		format.bmiHeader.biCompression = BI_RGB;
		// pixels получает адрес, действительный до удаления bitmap.
		void *pixels = nullptr;
		bitmap = CreateDIBSection(dc, &format, DIB_RGB_COLORS, &pixels, nullptr, 0);
		if (!bitmap || !pixels) {
			releaseSurface();
			return false;
		}
		previousBitmap = SelectObject(dc, bitmap);
		if (!previousBitmap) {
			releaseSurface();
			return false;
		}
		bits = static_cast<uchar *>(pixels);
		surfaceSize = size;
		return true;
	}

	// Возвращает исходную карту пикселей в DC перед освобождением контекста и рабочего DIB.
	void releaseSurface()
	{
		if (previousBitmap) {
			SelectObject(dc, previousBitmap);
			previousBitmap = nullptr;
		}
		if (dc) {
			DeleteDC(dc);
			dc = nullptr;
		}
		if (bitmap) {
			DeleteObject(bitmap);
			bitmap = nullptr;
		}
		bits = nullptr;
		surfaceSize = {};
	}

	// module — заимствованный дескриптор DLL или исполняемого файла с оконной процедурой.
	HMODULE module = nullptr;
	// classRegistered отмечает регистрацию класса именно этим объектом.
	bool classRegistered = false;
	// window — собственный HWND без Qt-обёртки и связи с главным окном OBS.
	HWND window = nullptr;
	// dc — собственный контекст памяти для передачи кадров в UpdateLayeredWindow.
	HDC dc = nullptr;
	// bitmap — собственная DIB, выбранная в dc на время использования.
	HBITMAP bitmap = nullptr;
	// previousBitmap хранит исходную карту пикселей этого DC, заимствованную до восстановления при очистке.
	HGDIOBJ previousBitmap = nullptr;
	// bits заимствует начало массива пикселей bitmap для QImage.
	uchar *bits = nullptr;
	// surfaceSize соответствует границам выделенной DIB в физических пикселях.
	QSize surfaceSize;
	// placementHint содержит подпись рамки. Пустое состояние означает игровой режим HWND.
	const std::optional<QString> placementHint;
	// dragOffset задаёт расстояние от угла до курсора в пределах текущего захвата.
	std::optional<QPoint> dragOffset;
	// dragPosition хранит последний успешно перенесённый угол в экранных пикселях до фиксации.
	std::optional<QPoint> dragPosition;
};

// Следит за составом экранов, если объект создан в приложении с GUI.
// В тестах с offscreen эти сигналы не могут открыть нативное окно.
ChatOverlayWindow::ChatOverlayWindow(QObject *parent)
	: QObject(parent),
	  messageSpacing_(ChatPreferences::DefaultMessageSpacing)
{
	// application заимствовано у хоста. Без QGuiApplication оконный backend недоступен.
	auto *application = qobject_cast<QGuiApplication *>(QCoreApplication::instance());
	if (!application) {
		return;
	}
	application->installEventFilter(this);
	// screens — список доступных на момент создания экранов Qt.
	const auto screens = application->screens();
	// screen — очередной экран, чьи рабочая область и DPI могут меняться при показе.
	for (QScreen *screen : screens) {
		observeScreen(screen);
	}

	// Обработчик screenAdded сначала подключает наблюдение, затем подгоняет уже видимое окно.
	connect(application, &QGuiApplication::screenAdded, this, [this](QScreen *screen) {
		observeScreen(screen);
		refreshVisible();
	});
	connect(application, &QGuiApplication::screenRemoved, this, &ChatOverlayWindow::refreshVisible,
		Qt::QueuedConnection);
}

// RAII уничтожает нативное окно и класс синхронно в потоке владельца.
ChatOverlayWindow::~ChatOverlayWindow() = default;

// Обновляет параметры целиком, чтобы кадр не рисовался с промежуточной геометрией.
void ChatOverlayWindow::setSettings(QRect logicalGeometry, int backgroundOpacity, int textOpacity, int messageSpacing)
{
	backgroundOpacity = std::clamp(backgroundOpacity, 10, 100);
	textOpacity = std::clamp(textOpacity, 10, 100);
	messageSpacing = std::clamp(messageSpacing, 0, ChatPreferencesStore::MaxMessageSpacing);
	if (logicalGeometry_ == logicalGeometry && backgroundOpacity_ == backgroundOpacity &&
	    textOpacity_ == textOpacity && messageSpacing_ == messageSpacing) {
		return;
	}
	logicalGeometry_ = logicalGeometry;
	backgroundOpacity_ = backgroundOpacity;
	textOpacity_ = textOpacity;
	messageSpacing_ = messageSpacing;
	refreshVisible();
}

// Публикует свежую ленту сразу. При отзыве контекста пустой кадр заменяет старое содержимое
// до возврата из вызова, а ошибка публикации закрывает окно.
void ChatOverlayWindow::setLines(QList<ChatOverlayLine> lines)
{
	lines_ = std::move(lines);
	refreshVisible();
}

// Проверяет Win32-флаг показа. Прозрачное окно с пустой лентой сохраняет состояние «показано».
bool ChatOverlayWindow::isVisible() const
{
	return native_ && IsWindowVisible(native_->window);
}

// Возвращает ключ для локализации причины отказа в интерфейсе плагина.
QString ChatOverlayWindow::statusKey() const
{
	return statusKey_;
}

// Инициализирует скрытое окно пустой поверхностью. Публикация содержимого и показ
// происходят только после установки и чтения точного WDA_EXCLUDEFROMCAPTURE.
void ChatOverlayWindow::requestShow()
{
	if (!isVisible())
		showProtected({});
}

// Открывает рамку независимо от прежней видимости. Новое окно проходит ту же проверку защиты.
void ChatOverlayWindow::beginPlacement(QString hint)
{
	if (!isPlacing())
		showProtected(std::move(hint));
}

// Принимает последнее положение мыши и показывает ленту в игровом режиме.
std::optional<QPoint> ChatOverlayWindow::finishPlacement()
{
	if (!isPlacing())
		return {};
	// position получает точку только после фактического перемещения и ограничения рабочей областью.
	std::optional<QPoint> position;
	if (native_->dragPosition) {
		// placed выбирает экран по фактической позиции рамки и переводит её в координаты профиля.
		const auto placed = placeOverlay(logicalGeometry_, native_->dragPosition);
		if (placed) {
			position = placed->logicalTopLeft;
			logicalGeometry_.moveTopLeft(*position);
		}
	}
	showProtected({});
	return position;
}

// Режим размещения существует только пока виден соответствующий защищённый HWND.
bool ChatOverlayWindow::isPlacing() const
{
	return isVisible() && native_->placementHint.has_value();
}

// Освобождает предыдущее окно до смены стиля ввода. Проверяет защиту нового HWND
// перед выводом рамки или сообщений и повторно перед неактивирующим показом.
void ChatOverlayWindow::showProtected(std::optional<QString> placementHint)
{
	native_.reset();
	if (!qobject_cast<QGuiApplication *>(QCoreApplication::instance()) ||
	    QGuiApplication::platformName() != QStringLiteral("windows") || !supportsCaptureExclusion()) {
		fail(QStringLiteral("Chat.Overlay.Unsupported"));
		return;
	}

	// composition получает отдельное подтверждение работы DWM до создания окна.
	BOOL composition = FALSE;
	if (FAILED(DwmIsCompositionEnabled(&composition)) || !composition) {
		fail(QStringLiteral("Chat.Overlay.ProtectionFailed"));
		return;
	}

	// placement задаёт рабочую область и размер первой поверхности.
	const auto placement = placeOverlay(logicalGeometry_);
	native_ = std::make_unique<NativeWindow>(std::move(placementHint));
	if (!placement || !native_->create() ||
	    !native_->present(*placement, {}, backgroundOpacity_, textOpacity_, messageSpacing_, false)) {
		fail(QStringLiteral("Chat.Overlay.PresentationFailed"));
		return;
	}
	if (!SetWindowDisplayAffinity(native_->window, WDA_EXCLUDEFROMCAPTURE) || !native_->hasCaptureExclusion()) {
		fail(QStringLiteral("Chat.Overlay.ProtectionFailed"));
		return;
	}
	if ((native_->placementHint || !lines_.isEmpty()) &&
	    !native_->present(*placement, lines_, backgroundOpacity_, textOpacity_, messageSpacing_)) {
		fail(QStringLiteral("Chat.Overlay.PresentationFailed"));
		return;
	}
	if (!native_->hasCaptureExclusion()) {
		fail(QStringLiteral("Chat.Overlay.ProtectionFailed"));
		return;
	}
	if (!SetWindowPos(native_->window, HWND_TOPMOST, 0, 0, 0, 0,
			  SWP_NOACTIVATE | SWP_NOMOVE | SWP_NOSIZE | SWP_SHOWWINDOW) ||
	    !isVisible()) {
		fail(QStringLiteral("Chat.Overlay.PresentationFailed"));
		return;
	}
	statusKey_.clear();
	emit stateChanged();
}

// Снимает нативное окно и сообщает владельцу фактическую видимость.
void ChatOverlayWindow::requestHide()
{
	native_.reset();
	emit stateChanged();
}

// Перечитывает палитру после того, как OBS и Qt закончили обработку смены темы.
bool ChatOverlayWindow::eventFilter(QObject *watched, QEvent *event)
{
	if (watched == QCoreApplication::instance() && event->type() == QEvent::ApplicationPaletteChange)
		QMetaObject::invokeMethod(this, &ChatOverlayWindow::refreshVisible, Qt::QueuedConnection);
	return QObject::eventFilter(watched, event);
}

// Перепроверяет геометрию после сигнала Qt. Очередь даёт платформе обновить
// список экранов и их масштабы до расчёта нового физического прямоугольника.
void ChatOverlayWindow::observeScreen(QScreen *screen)
{
	connect(screen, &QScreen::geometryChanged, this, &ChatOverlayWindow::refreshVisible, Qt::QueuedConnection);
	connect(screen, &QScreen::availableGeometryChanged, this, &ChatOverlayWindow::refreshVisible,
		Qt::QueuedConnection);
	connect(screen, &QScreen::physicalDotsPerInchChanged, this, &ChatOverlayWindow::refreshVisible,
		Qt::QueuedConnection);
}

// Проверяет affinity перед каждой записью в уже показанное окно. Любой
// сбой оставляет оверлей закрытым, в том числе при очистке прежнего контекста.
void ChatOverlayWindow::refreshVisible()
{
	if (!isVisible()) {
		return;
	}
	if (!native_->hasCaptureExclusion()) {
		fail(QStringLiteral("Chat.Overlay.ProtectionFailed"));
		return;
	}
	// placement учитывает актуальные экраны и последнюю физическую точку временного размещения.
	const auto placement = placeOverlay(logicalGeometry_, native_->dragPosition);
	if (!placement || !native_->present(*placement, lines_, backgroundOpacity_, textOpacity_, messageSpacing_)) {
		fail(QStringLiteral("Chat.Overlay.PresentationFailed"));
	}
}

// Убирает окно до передачи причины отказа. Следующий показ создаст новый HWND.
void ChatOverlayWindow::fail(const QString &key)
{
	native_.reset();
	statusKey_ = key;
	emit stateChanged();
}

} // namespace gost
