#pragma once

#include <QMap>
#include <QRect>
#include <QStringList>

namespace gost {

// Параметры оверлея и полная ссылка, применённая для одного профиля OBS.
struct ChatPreferences {
	// Начальный промежуток между соседними сообщениями в логических пикселях.
	static constexpr int DefaultMessageSpacing = 10;

	// url остаётся пустым до первого подключения чата.
	QString url;
	// geometry задаёт положение и размер окна в логических координатах рабочего стола.
	QRect geometry{24, 24, 480, 320};
	// backgroundOpacity задаёт непрозрачность подложки в процентах от 10 до 100.
	int backgroundOpacity = 100;
	// textOpacity задаёт непрозрачность символов независимо от подложки.
	int textOpacity = 100;
	// messageSpacing применяется между целыми сообщениями, включая сообщения одного автора.
	int messageSpacing = DefaultMessageSpacing;
};

// Хранит предпочтения чата независимо от основного формата настроек медиаплагина.
// Вызывается в GUI-потоке. Ошибки записи оставляют применённые значения в памяти.
class ChatPreferencesStore final {
public:
	// Читает отдельный файл filePath. Пустой путь запрещает запись в неявное место.
	explicit ChatPreferencesStore(QString filePath);

	// Возвращает предпочтения точного UUID либо начальные значения для нового профиля.
	ChatPreferences preferences(const QString &profileUuid) const;

	// Применяет новые предпочтения в памяти и возвращает факт записи на диск.
	// workingProfileUuids сохраняет разрешимые в текущем сеансе UUID, включая временные.
	// savedProfileUuids взят из подтверждённого реестра, identitySaved доказывает сохранность пары UUID и каталога.
	bool store(const QString &profileUuid, ChatPreferences preferences, const QStringList &workingProfileUuids,
		   const QStringList &savedProfileUuids, bool identitySaved);

	// Возвращает ошибку чтения файла или ошибку записи указанного профиля.
	const char *statusKey(const QString &profileUuid) const noexcept;

	// Предельная величина координаты в логических единицах защищает геометрию от переполнения.
	static constexpr int MaxPosition = 131072;
	// MinSize задаёт нижний предел ширины и высоты в логических единицах.
	static constexpr int MinSize = 32;
	// MaxSize ограничивает каждую сторону. Окно отдельно проверяет физический размер буфера.
	static constexpr int MaxSize = 4096;
	// MaxMessageSpacing ограничивает промежуток между сообщениями в логических пикселях.
	static constexpr int MaxMessageSpacing = 32;

private:
	// Принимает документ целиком. При отказе сохраняет исходный файл и запрещает его перезапись.
	void load();
	// Сохраняет подтверждённые записи атомарной заменой файла.
	bool save(const QMap<QString, ChatPreferences> &candidate);

	// Абсолютный путь файла чата в том же каталоге, что и основной файл плагина.
	QString filePath_;
	// records_ связывает настройки каждого профиля с его устойчивым UUID.
	QMap<QString, ChatPreferences> records_;
	// savedRecords_ хранит последнюю записанную версию без временных изменений остальных профилей.
	QMap<QString, ChatPreferences> savedRecords_;
	// profileStatusKeys_ сообщает, для какого рабочего UUID принятые значения не записались.
	QMap<QString, const char *> profileStatusKeys_;
	// fileStatusKey_ запрещает запись при ошибке чтения или отсутствии явного пути.
	const char *fileStatusKey_ = "";
};

} // namespace gost
