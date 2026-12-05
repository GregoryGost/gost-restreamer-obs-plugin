#include "ui/chat-page.hpp"

#include "core/chat-controller.hpp"

#include <QFormLayout>
#include <QGroupBox>
#include <QHBoxLayout>
#include <QLabel>
#include <QLineEdit>
#include <QPlainTextEdit>
#include <QPushButton>
#include <QScrollArea>
#include <QSpinBox>
#include <QStringList>
#include <QVBoxLayout>

namespace gost {
namespace {

// Показывает переведённое состояние обычным текстом и освобождает место, если сообщения сейчас нет.
void setStatus(QLabel &label, const QString &value)
{
	label.setText(value);
	label.setVisible(!value.isEmpty());
}

// Внутренняя форма хранит черновики отдельно от применённых значений и переживает скрытие окна управления.
class ChatPage final : public QWidget {
public:
	// Создаёт формы и привязывает обновления к времени жизни страницы в GUI-потоке.
	ChatPage(ChatController &controller, const TextLookup &text, QWidget *parent);

private:
	// Создаёт поле целого параметра окна и добавляет его с подписью в переданную форму.
	QSpinBox *addWindowValue(QFormLayout &form, const char *label, int minimum, int maximum);
	// Создаёт именованную подпись для состояния без ссылок или автоматической интерпретации разметки.
	QLabel *makeStatus(const char *objectName);
	// Восстанавливает ссылку, размеры, непрозрачность и интервал при выборе профиля.
	void readProfile();
	// Отражает применённую ссылку, сохраняя черновик параметров окна.
	void readLink();
	// Обновляет доступность действий и сообщения, не заменяя пользовательский ввод.
	void refresh();

	// controller_ заимствован до удаления страницы Runtime.
	ChatController &controller_;
	// text_ переводит подписи и статические ключи ошибок без доступа к сети.
	TextLookup text_;
	// link_ содержит редактируемую полную ссылку, connect_ применяет её по запросу.
	QLineEdit *link_ = nullptr;
	QPushButton *connect_ = nullptr;
	// width_ и height_ содержат размеры в логических единицах.
	QSpinBox *width_ = nullptr;
	QSpinBox *height_ = nullptr;
	// backgroundOpacity_ и textOpacity_ задают проценты подложки и текста соответственно.
	QSpinBox *backgroundOpacity_ = nullptr;
	QSpinBox *textOpacity_ = nullptr;
	// messageSpacing_ задаёт добавочный промежуток между сообщениями в логических пикселях.
	QSpinBox *messageSpacing_ = nullptr;
	// applyWindow_ сохраняет черновик параметров окна для текущего профиля.
	QPushButton *applyWindow_ = nullptr;
	// placement_ открывает рамку для перетаскивания либо фиксирует новую точку.
	QPushButton *placement_ = nullptr;
	// start_ создаёт тест, stop_ останавливает его, clear_ очищает сообщения в текущем чате.
	QPushButton *start_ = nullptr;
	QPushButton *stop_ = nullptr;
	QPushButton *clear_ = nullptr;
	// connectionStatus_ отражает наблюдение, operationStatus_ — независимый результат команды.
	QLabel *connectionStatus_ = nullptr;
	QLabel *operationStatus_ = nullptr;
	// linkStatus_ выводит ошибку ввода, settingsStatus_ — ошибку локального файла.
	QLabel *linkStatus_ = nullptr;
	QLabel *settingsStatus_ = nullptr;
	// overlayStatus_ сообщает об отказе показа защищённого окна или отсутствии меню.
	QLabel *overlayStatus_ = nullptr;
	// sourceStatus_ перечисляет состояния подключений площадок, gapStatus_ отдельно отмечает потерянные сообщения.
	QPlainTextEdit *sourceStatus_ = nullptr;
	QLabel *gapStatus_ = nullptr;
};

ChatPage::ChatPage(ChatController &controller, const TextLookup &text, QWidget *parent)
	: QWidget(parent),
	  controller_(controller),
	  text_(text)
{
	setObjectName(QStringLiteral("chatPage"));
	// layout упорядочивает формы в пределах одной страницы с прокруткой.
	auto *layout = new QVBoxLayout(this);
	// source объединяет поле подключения и относящиеся к нему статусы.
	auto *source = new QGroupBox(text_("Chat.Source"), this);
	// sourceLayout размещает адрес рядом с кнопкой и объясняет, что ожидается полная ссылка.
	auto *sourceLayout = new QFormLayout(source);
	sourceLayout->setRowWrapPolicy(QFormLayout::WrapLongRows);
	// linkRow делит место между растягиваемым адресом и кнопкой подключения.
	auto *linkRow = new QHBoxLayout;
	link_ = new QLineEdit(source);
	link_->setObjectName(QStringLiteral("chatOverlayUrl"));
	link_->setPlaceholderText(QStringLiteral("https://host/chat/overlay?stream_id=…"));
	connect_ = new QPushButton(text_("Chat.Connect"), source);
	connect_->setObjectName(QStringLiteral("chatConnectButton"));
	linkRow->addWidget(link_, 1);
	linkRow->addWidget(connect_);
	// linkLabel переводит фокус на поле адреса при выборе его подписи.
	auto *linkLabel = new QLabel(text_("Chat.Link"), source);
	linkLabel->setBuddy(link_);
	sourceLayout->addRow(linkLabel, linkRow);
	linkStatus_ = makeStatus("chatLinkStatus");
	connectionStatus_ = makeStatus("chatConnectionStatus");
	sourceStatus_ = new QPlainTextEdit(source);
	sourceStatus_->setObjectName(QStringLiteral("chatSourceStatus"));
	sourceStatus_->setAccessibleName(text_("Chat.SourceStatuses"));
	sourceStatus_->setReadOnly(true);
	sourceStatus_->setMaximumHeight(sourceStatus_->fontMetrics().lineSpacing() * 6 + 12);
	gapStatus_ = makeStatus("chatGapStatus");
	sourceLayout->addRow(linkStatus_);
	sourceLayout->addRow(connectionStatus_);
	sourceLayout->addRow(sourceStatus_);
	sourceLayout->addRow(gapStatus_);
	layout->addWidget(source);

	// window объединяет параметры одного оверлея и сообщение об ошибке его показа.
	auto *window = new QGroupBox(text_("Chat.Window"), this);
	// windowLayout ставит подписи рядом с числовыми параметрами окна.
	auto *windowLayout = new QFormLayout(window);
	width_ = addWindowValue(*windowLayout, "Chat.Width", ChatPreferencesStore::MinSize,
				ChatPreferencesStore::MaxSize);
	height_ = addWindowValue(*windowLayout, "Chat.Height", ChatPreferencesStore::MinSize,
				 ChatPreferencesStore::MaxSize);
	backgroundOpacity_ = addWindowValue(*windowLayout, "Chat.BackgroundOpacity", 10, 100);
	backgroundOpacity_->setObjectName(QStringLiteral("chatOverlayBackgroundOpacity"));
	backgroundOpacity_->setSuffix(QStringLiteral(" %"));
	textOpacity_ = addWindowValue(*windowLayout, "Chat.TextOpacity", 10, 100);
	textOpacity_->setObjectName(QStringLiteral("chatOverlayTextOpacity"));
	textOpacity_->setSuffix(QStringLiteral(" %"));
	messageSpacing_ =
		addWindowValue(*windowLayout, "Chat.MessageSpacing", 0, ChatPreferencesStore::MaxMessageSpacing);
	messageSpacing_->setObjectName(QStringLiteral("chatOverlayMessageSpacing"));
	messageSpacing_->setSuffix(text_("Chat.PixelSuffix"));
	applyWindow_ = new QPushButton(text_("Chat.ApplyWindow"), window);
	applyWindow_->setObjectName(QStringLiteral("chatApplyWindowButton"));
	placement_ = new QPushButton(window);
	placement_->setObjectName(QStringLiteral("chatOverlayPlacementButton"));
	overlayStatus_ = makeStatus("chatOverlayStatus");
	windowLayout->addRow(applyWindow_);
	windowLayout->addRow(placement_);
	windowLayout->addRow(overlayStatus_);
	layout->addWidget(window);

	// messages содержит команды для подключённого чата и отдельный результат отправки.
	auto *messages = new QGroupBox(text_("Chat.Messages"), this);
	// messagesLayout сохраняет результат команды рядом с её кнопками.
	auto *messagesLayout = new QVBoxLayout(messages);
	// commandRow размещает действия вместе без переключения страницы.
	auto *commandRow = new QHBoxLayout;
	start_ = new QPushButton(text_("Chat.StartTest"), messages);
	start_->setObjectName(QStringLiteral("chatStartTestButton"));
	stop_ = new QPushButton(text_("Chat.StopTest"), messages);
	stop_->setObjectName(QStringLiteral("chatStopTestButton"));
	clear_ = new QPushButton(text_("Chat.Clear"), messages);
	clear_->setObjectName(QStringLiteral("chatClearButton"));
	commandRow->addWidget(start_);
	commandRow->addWidget(stop_);
	commandRow->addWidget(clear_);
	commandRow->addStretch();
	messagesLayout->addLayout(commandRow);
	operationStatus_ = makeStatus("chatOperationStatus");
	messagesLayout->addWidget(operationStatus_);
	layout->addWidget(messages);
	settingsStatus_ = makeStatus("chatSettingsStatus");
	layout->addWidget(settingsStatus_);
	layout->addStretch();

	// Обработчик подключения применяет только значение поля ссылки.
	QObject::connect(connect_, &QPushButton::clicked, this, [this] { controller_.connectLink(link_->text()); });
	QObject::connect(link_, &QLineEdit::returnPressed, connect_, &QPushButton::click);
	QObject::connect(link_, &QLineEdit::textChanged, this, &ChatPage::refresh);
	// Кнопка параметров применяет размеры, непрозрачность и промежуток сразу. Положение задаёт рамка.
	QObject::connect(applyWindow_, &QPushButton::clicked, this, [this] {
		controller_.applyWindowSettings(QSize(width_->value(), height_->value()), backgroundOpacity_->value(),
						textOpacity_->value(), messageSpacing_->value());
	});
	QObject::connect(placement_, &QPushButton::clicked, &controller_, &ChatController::togglePlacement);
	QObject::connect(start_, &QPushButton::clicked, &controller_.feed(), &ChatFeedController::startTest);
	QObject::connect(stop_, &QPushButton::clicked, &controller_.feed(), &ChatFeedController::stopTest);
	QObject::connect(clear_, &QPushButton::clicked, &controller_.feed(), &ChatFeedController::clear);
	QObject::connect(&controller_, &ChatController::changed, this, &ChatPage::refresh);
	QObject::connect(&controller_, &ChatController::profileChanged, this, &ChatPage::readProfile);
	QObject::connect(&controller_, &ChatController::linkApplied, this, &ChatPage::readLink);
	readProfile();
}

QSpinBox *ChatPage::addWindowValue(QFormLayout &form, const char *label, int minimum, int maximum)
{
	// input редактирует одно значение в допустимом диапазоне независимо от размеров других полей.
	auto *input = new QSpinBox(this);
	input->setRange(minimum, maximum);
	form.addRow(text_(label), input);
	return input;
}

QLabel *ChatPage::makeStatus(const char *objectName)
{
	// label остаётся обычным текстом и переносит длинный перевод внутри страницы.
	auto *label = new QLabel(this);
	label->setObjectName(QString::fromLatin1(objectName));
	label->setTextFormat(Qt::PlainText);
	label->setWordWrap(true);
	return label;
}

void ChatPage::readProfile()
{
	// preferences содержит только значения выбранного профиля либо начальные параметры.
	const auto preferences = controller_.preferences();
	width_->setValue(preferences.geometry.width());
	height_->setValue(preferences.geometry.height());
	backgroundOpacity_->setValue(preferences.backgroundOpacity);
	textOpacity_->setValue(preferences.textOpacity);
	messageSpacing_->setValue(preferences.messageSpacing);
	readLink();
}

void ChatPage::readLink()
{
	link_->setText(controller_.preferences().url);
	refresh();
}

void ChatPage::refresh()
{
	// feed предоставляет состояния чтения и команды для текущей ссылки.
	const auto &feed = controller_.feed();
	// resolved разрешает применять настройки, только когда OBS подтвердил профиль.
	const bool resolved = !controller_.profileUuid().isEmpty();
	// commands указывает на возможность отправки по применённой ссылке независимо от черновика и наблюдения.
	const bool commands = resolved && feed.hasTarget() && !feed.operationPending();
	link_->setEnabled(resolved);
	connect_->setEnabled(resolved && !link_->text().trimmed().isEmpty());
	width_->setEnabled(resolved);
	height_->setEnabled(resolved);
	backgroundOpacity_->setEnabled(resolved);
	textOpacity_->setEnabled(resolved);
	messageSpacing_->setEnabled(resolved);
	applyWindow_->setEnabled(resolved);
	placement_->setEnabled(controller_.canPlace());
	placement_->setText(text_(controller_.isPlacing() ? "Chat.Overlay.Lock" : "Chat.Overlay.Unlock"));
	start_->setEnabled(commands && !feed.hasLiveSession());
	stop_->setEnabled(commands && !feed.hasLiveSession());
	clear_->setEnabled(commands);

	// localized не обращается к таблице строк для отсутствующего сообщения.
	const auto localized = [this](const char *key) {
		return *key ? text_(key) : QString{};
	};
	setStatus(*connectionStatus_, resolved ? localized(feed.connectionStatusKey()) : text_("Chat.NoProfile"));
	// sources содержит одну строку на источник из проверенного состояния ленты.
	QStringList sources;
	// source передаёт идентификатор и проверенное серверное состояние без интерпретации разметки.
	for (const auto &source : feed.sourceStatuses()) {
		// stateKey преобразует значение закрытого набора в ключ перевода.
		const auto stateKey = QByteArray("Chat.SourceState.") + source.state.toLatin1();
		sources.push_back(text_("Chat.SourceStatus").arg(source.sourceId, text_(stateKey.constData())));
	}
	// sourceSummary ограничен моделью, а прокрутка сохраняет постоянную высоту формы.
	const auto sourceSummary = sources.join(u'\n');
	if (sourceStatus_->toPlainText() != sourceSummary)
		sourceStatus_->setPlainText(sourceSummary);
	sourceStatus_->setVisible(!sourceSummary.isEmpty());
	// gap отражает последнее подтверждённое сообщение о потерях из текущей ленты.
	const auto &gap = feed.gap();
	setStatus(*gapStatus_, gap ? text_("Chat.Gap").arg(gap->lost) : QString{});
	setStatus(*operationStatus_, localized(feed.operationStatusKey()));
	setStatus(*linkStatus_, localized(controller_.linkStatusKey()));
	setStatus(*settingsStatus_, localized(controller_.settingsStatusKey()));
	// overlayKey живёт до конца синхронного поиска перевода.
	const auto overlayKey = controller_.overlayStatusKey().toUtf8();
	setStatus(*overlayStatus_, localized(overlayKey.constData()));
}

} // namespace

QWidget *createChatPage(ChatController &controller, const TextLookup &text, QWidget *parent)
{
	// scroll освобождает окно управления от минимальной высоты всех форм чата.
	auto *scroll = new QScrollArea(parent);
	scroll->setFrameShape(QFrame::NoFrame);
	scroll->setWidgetResizable(true);
	scroll->setWidget(new ChatPage(controller, text, scroll));
	return scroll;
}

} // namespace gost
