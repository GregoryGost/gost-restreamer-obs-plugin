#include "core/chat-preferences-store.hpp"

#include "api/chat-target.hpp"

#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QJsonDocument>
#include <QJsonObject>
#include <QSaveFile>
#include <QUuid>

#include <utility>

namespace gost {
namespace {

// Ограничение всего локального документа применяется перед JSON-разбором и при записи.
constexpr qint64 MaxFileBytes = 1024 * 1024;
// Число записей соответствует пределу реестра профилей OBS в SettingsStore.
constexpr qsizetype MaxProfiles = 1024;
// LegacySchemaVersion хранит одну непрозрачность, SeparateOpacitySchemaVersion — два процента.
// SchemaVersion добавляет промежуток между сообщениями.
constexpr int LegacySchemaVersion = 1;
constexpr int SeparateOpacitySchemaVersion = 2;
constexpr int SchemaVersion = 3;

// Допускает устойчивый UUID без фигурных скобок в том виде, в котором его хранит SettingsStore.
bool validUuid(const QString &uuid)
{
	return !QUuid(uuid).isNull() && QUuid(uuid).toString(QUuid::WithoutBraces) == uuid;
}

// Проверяет диапазоны и ссылку перед принятием значений из файла или формы.
bool validPreferences(const ChatPreferences &preferences)
{
	// geometry передаёт координаты и размеры до подгонки окна к доступному экрану.
	const auto &geometry = preferences.geometry;
	return geometry.x() >= -ChatPreferencesStore::MaxPosition &&
	       geometry.x() <= ChatPreferencesStore::MaxPosition &&
	       geometry.y() >= -ChatPreferencesStore::MaxPosition &&
	       geometry.y() <= ChatPreferencesStore::MaxPosition && geometry.width() >= ChatPreferencesStore::MinSize &&
	       geometry.width() <= ChatPreferencesStore::MaxSize &&
	       geometry.height() >= ChatPreferencesStore::MinSize &&
	       geometry.height() <= ChatPreferencesStore::MaxSize && preferences.backgroundOpacity >= 10 &&
	       preferences.backgroundOpacity <= 100 && preferences.textOpacity >= 10 &&
	       preferences.textOpacity <= 100 && preferences.messageSpacing >= 0 &&
	       preferences.messageSpacing <= ChatPreferencesStore::MaxMessageSpacing &&
	       (preferences.url.isEmpty() || api::ChatTarget::fromUrl(preferences.url).has_value());
}

// Читает запись выбранной версии. Прежняя общая непрозрачность задаёт оба процента.
// Записи версий 1 и 2 получают начальный интервал между сообщениями.
bool decodePreferences(const QJsonObject &record, int version, ChatPreferences &preferences)
{
	// legacy отличает прежний общий процент. hasSpacing требует интервал в текущей версии.
	const bool legacy = version == LegacySchemaVersion;
	const bool hasSpacing = version == SchemaVersion;
	if (record.size() != (legacy ? 6 : 7) + (hasSpacing ? 1 : 0))
		return false;
	// url должен быть строкой, даже когда чат ещё не подключён.
	const auto url = record.value(QStringLiteral("url"));
	// x и y задают положение, width и height — размеры в логических координатах.
	const auto x = record.value(QStringLiteral("x")).toInt(ChatPreferencesStore::MaxPosition + 1);
	const auto y = record.value(QStringLiteral("y")).toInt(ChatPreferencesStore::MaxPosition + 1);
	const auto width = record.value(QStringLiteral("width")).toInt();
	const auto height = record.value(QStringLiteral("height")).toInt();
	// background берёт значение фона либо прежнее общее, text отдельно читает непрозрачность символов.
	const int background =
		record.value(legacy ? QStringLiteral("opacity") : QStringLiteral("background_opacity")).toInt();
	const int text = legacy ? background : record.value(QStringLiteral("text_opacity")).toInt();
	// spacing получает начальное значение для прежних форматов, а недопустимое поле вызывает отказ.
	const int spacing = hasSpacing ? record.value(QStringLiteral("message_spacing")).toInt(-1)
				       : ChatPreferences::DefaultMessageSpacing;
	if (!url.isString())
		return false;
	// Проверка размеров предшествует QRect, чтобы недопустимый ввод не переполнил вычисление его границ.
	if (x < -ChatPreferencesStore::MaxPosition || x > ChatPreferencesStore::MaxPosition ||
	    y < -ChatPreferencesStore::MaxPosition || y > ChatPreferencesStore::MaxPosition ||
	    width < ChatPreferencesStore::MinSize || width > ChatPreferencesStore::MaxSize ||
	    height < ChatPreferencesStore::MinSize || height > ChatPreferencesStore::MaxSize)
		return false;
	preferences = {url.toString(), QRect(x, y, width, height), background, text, spacing};
	return validPreferences(preferences);
}

} // namespace

// Загружает настройки для всех ранее сохранённых профилей из отдельного документа.
ChatPreferencesStore::ChatPreferencesStore(QString filePath) : filePath_(std::move(filePath))
{
	load();
}

// Отсутствие собственной записи у профиля означает начальную геометрию и отсутствие ссылки.
ChatPreferences ChatPreferencesStore::preferences(const QString &profileUuid) const
{
	return records_.value(profileUuid);
}

// Сохраняет принятые значения для текущего профиля, не перезаписывая нераспознанный файл.
// Реестр на диске определяет, можно ли восстановить те же настройки при следующем запуске.
bool ChatPreferencesStore::store(const QString &profileUuid, ChatPreferences preferences,
				 const QStringList &workingProfileUuids, const QStringList &savedProfileUuids,
				 bool identitySaved)
{
	if (!validUuid(profileUuid) || !workingProfileUuids.contains(profileUuid))
		return false;
	if (!validPreferences(preferences)) {
		profileStatusKeys_.insert(profileUuid, "Chat.Settings.Invalid");
		return false;
	}
	// entry указывает на рабочую запись. Профиль без долговечного UUID остаётся рабочим до выхода.
	for (auto entry = records_.begin(); entry != records_.end();) {
		if (workingProfileUuids.contains(entry.key()))
			++entry;
		else {
			profileStatusKeys_.remove(entry.key());
			entry = records_.erase(entry);
		}
	}
	if (!records_.contains(profileUuid) && records_.size() >= MaxProfiles) {
		profileStatusKeys_.insert(profileUuid, "Chat.Settings.WriteError");
		return false;
	}
	records_.insert(profileUuid, std::move(preferences));
	if (*fileStatusKey_)
		return false;
	if (!identitySaved || !savedProfileUuids.contains(profileUuid)) {
		profileStatusKeys_.insert(profileUuid, "Chat.Settings.UnsavedProfile");
		return false;
	}
	// candidate сохраняет прежние версии других профилей и принимает только изменение текущего.
	auto candidate = savedRecords_;
	// entry исключает из будущей записи UUID, отсутствующие в реестре на диске.
	for (auto entry = candidate.begin(); entry != candidate.end();) {
		if (savedProfileUuids.contains(entry.key()))
			++entry;
		else
			entry = candidate.erase(entry);
	}
	candidate.insert(profileUuid, records_.value(profileUuid));
	if (!save(candidate)) {
		profileStatusKeys_.insert(profileUuid, "Chat.Settings.WriteError");
		return false;
	}
	savedRecords_ = std::move(candidate);
	profileStatusKeys_.remove(profileUuid);
	return true;
}

// Предоставляет статус локального файла независимо от результата подключения чата.
const char *ChatPreferencesStore::statusKey(const QString &profileUuid) const noexcept
{
	return *fileStatusKey_ ? fileStatusKey_ : profileStatusKeys_.value(profileUuid, "");
}

// Разбирает и проверяет отдельный документ до принятия любой строки настроек.
void ChatPreferencesStore::load()
{
	if (filePath_.isEmpty()) {
		fileStatusKey_ = "Chat.Settings.PathUnavailable";
		return;
	}
	// file обозначает сохранённые настройки чата, которых может ещё не быть.
	QFile file(filePath_);
	if (!file.exists())
		return;
	if (!file.open(QIODevice::ReadOnly)) {
		fileStatusKey_ = "Chat.Settings.ReadError";
		return;
	}
	// reject помечает неподдерживаемый или повреждённый файл, чтобы следующие записи его сохранили.
	const auto reject = [this] {
		fileStatusKey_ = "Chat.Settings.InvalidFormat";
	};
	// bytes ограничивает вход даже при изменении длины файла с момента открытия.
	const auto bytes = file.read(MaxFileBytes + 1);
	if (file.error() != QFileDevice::NoError) {
		fileStatusKey_ = "Chat.Settings.ReadError";
		return;
	}
	if (bytes.size() > MaxFileBytes || !bytes.isValidUtf8()) {
		reject();
		return;
	}
	// root содержит поля документа. profiles — записи по UUID, version выбирает их схему.
	const auto root = QJsonDocument::fromJson(bytes).object();
	const auto profiles = root.value(QStringLiteral("profiles"));
	const int version = root.value(QStringLiteral("schema_version")).toInt();
	if (root.size() != 2 ||
	    (version != LegacySchemaVersion && version != SeparateOpacitySchemaVersion && version != SchemaVersion) ||
	    !profiles.isObject()) {
		reject();
		return;
	}
	// settings содержит непроверенные записи, parsed собирает проверенную замену рабочей карты.
	const auto settings = profiles.toObject();
	QMap<QString, ChatPreferences> parsed;
	if (settings.size() > MaxProfiles) {
		reject();
		return;
	}
	// entry перебирает настройки каждого UUID и отклоняет неоднозначную запись целиком.
	for (auto entry = settings.constBegin(); entry != settings.constEnd(); ++entry) {
		// preferences примет одну запись после проверки всех её полей.
		ChatPreferences preferences;
		if (!validUuid(entry.key()) || !decodePreferences(entry.value().toObject(), version, preferences)) {
			reject();
			return;
		}
		parsed.insert(entry.key(), std::move(preferences));
	}
	savedRecords_ = parsed;
	records_ = std::move(parsed);
}

// Фиксирует весь набор настроек чата одним успешным commit.
bool ChatPreferencesStore::save(const QMap<QString, ChatPreferences> &candidate)
{
	// profiles хранит JSON-карту, а entry адресует настройки её очередного профиля.
	QJsonObject profiles;
	for (auto entry = candidate.cbegin(); entry != candidate.cend(); ++entry) {
		profiles.insert(entry.key(),
				QJsonObject{{QStringLiteral("url"), entry->url},
					    {QStringLiteral("x"), entry->geometry.x()},
					    {QStringLiteral("y"), entry->geometry.y()},
					    {QStringLiteral("width"), entry->geometry.width()},
					    {QStringLiteral("height"), entry->geometry.height()},
					    {QStringLiteral("background_opacity"), entry->backgroundOpacity},
					    {QStringLiteral("text_opacity"), entry->textOpacity},
					    {QStringLiteral("message_spacing"), entry->messageSpacing}});
	}
	// bytes содержит итоговый документ, file заменяет прежнюю версию только при commit.
	const auto bytes = QJsonDocument(QJsonObject{{QStringLiteral("schema_version"), SchemaVersion},
						     {QStringLiteral("profiles"), profiles}})
				   .toJson(QJsonDocument::Compact);
	QSaveFile file(filePath_);
	file.setDirectWriteFallback(false);
	return bytes.size() <= MaxFileBytes && QDir().mkpath(QFileInfo(filePath_).absolutePath()) &&
	       file.open(QIODevice::WriteOnly) && file.write(bytes) == bytes.size() && file.commit();
}

} // namespace gost
