#ifndef TOKENSESSION_H
#define TOKENSESSION_H

#include <QtCore/QByteArray>
#include <QtCore/QObject>
#include <QtCore/QFuture>
#include <QtCore/QLibrary>
#include <QtCore/QString>
#include <QtCore/QStringList>
#include <QtCore/QVariantList>
#include <QtCore/QVariantMap>

// Проверка PIN пользователя на конкретном слоте. Операция выполняется одним
// изолированным циклом в рабочем потоке под общим мьютексом PKCS#11:
// C_Initialize → C_OpenSession → C_Login → [C_GetTokenInfo для флагов] →
// C_Logout → C_CloseSession → C_Finalize.
//
// Запоминание PIN (для USB): после успешного login() PIN хранится в оперативной
// памяти (m_cachedPin) и переиспользуется генерацией/импортом без повторного
// ввода. При отказе в повторном входе сбрасываем PIN и список объектов USB.
// PIN не логируется. При сбросе кэша очищаем его буфер.
class TokenSession : public QObject
{
    Q_OBJECT
    Q_PROPERTY(bool busy READ busy NOTIFY changed)
    Q_PROPERTY(int outcome READ outcome NOTIFY changed) // 0 — нет, 1 — успех, -1 — ошибка
    Q_PROPERTY(QString result READ result NOTIFY changed)
    Q_PROPERTY(QVariantList objects READ objects NOTIFY changed)
    Q_PROPERTY(bool objectsAvailable READ objectsAvailable NOTIFY changed)
    Q_PROPERTY(bool loggedIn READ loggedIn NOTIFY changed)
    Q_PROPERTY(qulonglong loggedInSlot READ loggedInSlot NOTIFY changed)
    // PEM последнего сформированного запроса на сертификат (CSR).
    Q_PROPERTY(QString lastCsr READ lastCsr NOTIFY changed)
    // Логически подключённый NFC-токен и его снимок объектов (см. ниже).
    Q_PROPERTY(QVariantMap nfcToken READ nfcToken NOTIFY changed)
    Q_PROPERTY(QVariantList nfcObjects READ nfcObjects NOTIFY changed)
    // Снимок объектов КриптоПро для NFC: читать CAPI можно только пока
    // устройство поднесено, поэтому результат сохраняется рядом с nfcObjects.
    Q_PROPERTY(QVariantList nfcCryptoProCertificates
               READ nfcCryptoProCertificates NOTIFY changed)
    Q_PROPERTY(QVariantList nfcCryptoProContainers
               READ nfcCryptoProContainers NOTIFY changed)
    Q_PROPERTY(QString nfcWarning READ nfcWarning NOTIFY nfcWarningChanged)
    Q_PROPERTY(bool nfcConnected READ nfcConnected NOTIFY changed)
    Q_PROPERTY(bool nfcAuthenticated READ nfcAuthenticated NOTIFY changed)
    // Серийники USB-токенов, логически отключённых (скрыты из списка).
    Q_PROPERTY(QStringList suppressedUsb READ suppressedUsb NOTIFY changed)

public:
    explicit TokenSession(QObject *parent = nullptr);
    ~TokenSession() override;

    TokenSession(QObject *parent, QFunctionPointer getFunctionList,
                 QFunctionPointer exPkcs7Sign = nullptr, QFunctionPointer exFreeBuffer = nullptr);
    Q_INVOKABLE void openUsb(qulonglong slotId, const QString &serial);
    Q_INVOKABLE bool usbReaderSelected(const QString &reader) const;
    Q_INVOKABLE void refreshUsbObjects();
    Q_INVOKABLE QVariantMap selectNfc(bool initial);
    QString nfcWarning() const { return m_nfcWarning; }

    bool busy() const { return m_busy; }
    int outcome() const { return m_outcome; }
    QString result() const { return m_result; }
    QVariantList objects() const { return m_objects; }
    bool objectsAvailable() const { return m_objectsAvailable; }
    bool loggedIn() const { return m_loggedIn; }
    qulonglong loggedInSlot() const { return m_cachedSlot; }
    QString lastCsr() const { return m_lastCsr; }
    QVariantMap nfcToken() const { return m_nfcToken; }
    QVariantList nfcObjects() const { return m_nfcObjects; }
    QVariantList nfcCryptoProCertificates() const { return m_nfcCryptoProCertificates; }
    QVariantList nfcCryptoProContainers() const { return m_nfcCryptoProContainers; }
    bool nfcConnected() const { return !m_nfcToken.isEmpty(); }
    bool nfcAuthenticated() const { return m_nfcAuthenticated; }
    QStringList suppressedUsb() const { return m_suppressedUsb; }

    // Вход по PIN + чтение всех объектов (сертификаты и ключи). При успехе PIN
    // запоминается (loggedIn=true) для последующих операций без повторного ввода.
    Q_INVOKABLE void login(qulonglong slotId, const QString &pin);
    // Чтение только сертификатов без входа (они видны без PIN).
    Q_INVOKABLE void preview(qulonglong slotId);
    // Вход по PIN + чтение всех объектов БЕЗ запоминания PIN — для NFC-подключения
    // (у NFC другая парадигма: PIN вводится в мастере на каждое подключение).
    Q_INVOKABLE void nfcRead(qulonglong slotId, const QString &pin);
    // Сброс запомненного входа (кнопка «Разлогиниться»): обнуляет PIN и объекты.
    Q_INVOKABLE void logout();
    // Генерация ключевой пары на токене (вход по PIN, R/W-сессия, C_GenerateKeyPair),
    // затем перечитывание объектов. algorithm: "gost256"/"gost512"/"rsa2048"/"rsa4096".
    Q_INVOKABLE void generateKeyPair(qulonglong slotId, const QString &pin,
                                     const QString &algorithm, const QString &label);
    // То же с запомненным PIN (USB, после login на этом же слоте).
    Q_INVOKABLE void generateKeyPairCached(qulonglong slotId, const QString &algorithm,
                                           const QString &label);
    // Импорт X.509-сертификата из файла на токен (вход по PIN, R/W-сессия,
    // C_CreateObject) с приклеиванием к ключевой паре по открытому ключу; затем
    // перечитывание объектов.
    Q_INVOKABLE void importCertificate(qulonglong slotId, const QString &pin,
                                       const QString &filePath, const QString &label);
    // То же с запомненным PIN (USB, после login на этом же слоте).
    Q_INVOKABLE void importCertificateCached(qulonglong slotId, const QString &filePath,
                                             const QString &label);
    // Удаление объектов пары по CKA_ID: вход по PIN, R/W-сессия, C_DestroyObject;
    // затем перечитывание объектов. certificateDerB64 — выбранный сертификат:
    // удаляются только его копии, другие сертификаты пары остаются; пусто —
    // сертификат не удаляется (карточка ключевой пары). keysToo — также ключи
    // пары (все объекты этого CKA_ID, кроме сертификатов).
    Q_INVOKABLE void deleteObjects(qulonglong slotId, const QString &pin,
                                   const QString &idHex, const QString &certificateDerB64,
                                   bool keysToo);
    // То же с запомненным PIN (USB, после login на этом же слоте).
    Q_INVOKABLE void deleteObjectsCached(qulonglong slotId, const QString &idHex,
                                         const QString &certificateDerB64, bool keysToo);
    // Удаление ТОЛЬКО выбранного сертификата (публичный объект) БЕЗ входа:
    // R/W-сессия без C_Login → C_DestroyObject его копий → перечитывание
    // публичных объектов. Если токен требует входа для удаления — вернёт ошибку.
    Q_INVOKABLE void deleteCertPublic(qulonglong slotId, const QString &idHex,
                                      const QString &certificateDerB64);
    Q_INVOKABLE QString csrFieldError(const QString &country, const QString &email) const;
    // Формирование запроса на сертификат (PKCS#10) для пары по CKA_ID: вход по PIN,
    // построение и подпись CertificationRequestInfo закрытым ключом на токене
    // (механизм по типу ключа). PEM кладётся в property lastCsr. Поля DN — Subject.
    Q_INVOKABLE void createCsr(qulonglong slotId, const QString &pin, const QString &idHex,
                               const QString &commonName, const QString &organization,
                               const QString &organizationUnit, const QString &country,
                               const QString &locality, const QString &state,
                               const QString &email);
    // То же с запомненным PIN (USB, после login на этом же слоте).
    Q_INVOKABLE void createCsrCached(qulonglong slotId, const QString &idHex,
                                     const QString &commonName, const QString &organization,
                                     const QString &organizationUnit, const QString &country,
                                     const QString &locality, const QString &state,
                                     const QString &email);
    // CMS/PKCS#7-подпись выбранного файла закрытым ключом сертификата по
    // CKA_ID. certificateDerB64 фиксирует именно выбранный сертификат, если на
    // одной ключевой паре лежит несколько сертификатов. detached=true → .p7s,
    // false → attached .p7m. Готовый файл не перезаписывает существующий.
    Q_INVOKABLE void signCms(qulonglong slotId, const QString &pin,
                             const QString &idHex, const QString &certificateDerB64,
                             const QString &sourcePath, bool detached,
                             const QString &outputDir, const QString &outputName);
    // То же через запомненный USB-PIN.
    Q_INVOKABLE void signCmsCached(qulonglong slotId, const QString &idHex,
                                   const QString &certificateDerB64,
                                   const QString &sourcePath, bool detached,
                                   const QString &outputDir, const QString &outputName);
    // Логически подключённый NFC-токен: снимок объектов сохраняется, чтобы
    // вернуться к его сертификатам без повторного поднесения.
    Q_INVOKABLE void commitNfc(const QVariantMap &token, bool authenticated);
    Q_INVOKABLE void updateNfcObjects();                  // обновить снимок после операции по NFC
    // Сохранить снимок объектов КриптоПро, прочитанный в том же поднесении.
    Q_INVOKABLE void setNfcCryptoPro(const QVariantList &certificates,
                                     const QVariantList &containers);
    Q_INVOKABLE void setNfcLabel(const QString &label);   // обновить метку в снимке (после смены по NFC)
    Q_INVOKABLE void disconnectNfc();                     // логически отключить NFC-токен
    // Логически отключить USB-токен: скрыть из списка до физического переподключения.
    Q_INVOKABLE void suppressUsb(const QString &serial);
    // Синхронизация со списком TokenWatcher: сброс входа при пропаже USB-слота и
    // снятие подавления с серийников, которых больше нет. Вызывается при изменении
    // списка TokenWatcher. До успешного опроса нельзя использовать старый список для операции.
    Q_INVOKABLE void syncWithTokens(const QVariantList &tokens, bool verified = true);
    Q_INVOKABLE void clear();

    // Управление PIN (v0.5), изолированный цикл под общим мьютексом:
    //  - смена PIN пользователя: C_Login(USER,old) → C_SetPIN(old,new) → C_Logout;
    //  - смена PIN администратора (SO): C_Login(SO,old) → C_SetPIN(old,new) → C_Logout;
    //  - разблокировка PIN пользователя: C_Login(SO) → C_EX_UnblockUserPIN → C_Logout
    //    (сброс счётчика попыток; сам PIN не меняется).
    // Успешная смена пользовательского PIN сбрасывает запомненный вход.
    Q_INVOKABLE void changeUserPin(qulonglong slotId, const QString &oldPin, const QString &newPin);
    Q_INVOKABLE void changeSoPin(qulonglong slotId, const QString &oldSoPin, const QString &newSoPin);
    Q_INVOKABLE void unblockUserPin(qulonglong slotId, const QString &soPin);
    // Смена метки токена (vendor C_EX_SetTokenName) с входом пользователя.
    Q_INVOKABLE void changeTokenLabel(qulonglong slotId, const QString &userPin, const QString &label);

    // Экспорт сертификата (тело из derB64, без закрытого ключа) в выбранный
    // пользователем формат ("pem"/"der"), каталог и имя файла. Возвращает
    // человекочитаемое сообщение (путь или ошибку). Синхронно — файл небольшой.
    Q_INVOKABLE QString exportCertificate(const QString &derB64, const QString &format,
                                          const QString &dirPath, const QString &baseName);
    // Сохранить PEM запроса на сертификат (CSR) в файл (.csr). Синхронно.
    Q_INVOKABLE QString saveCsrToFile(const QString &pem, const QString &dirPath,
                                      const QString &baseName);
    // Каталог по умолчанию для плейсхолдера пути (загрузки → документы → дом).
    Q_INVOKABLE QString defaultExportDir();

signals:
    void changed();
    void nfcWarningChanged();
    void finished(int outcome, const QString &message, const QVariantList &objects,
                  bool objectsAvailable = true); // из рабочего потока
    void csrFinished(int outcome, const QString &message, const QString &pem);        // из рабочего потока

private:
    bool canStartDeviceOperation();
    bool canUseCachedPin(qulonglong slotId);
    void run(qulonglong slotId, const QString &pin, bool doLogin);
    void onFinished(int outcome, const QString &message, const QVariantList &objects,
                    bool objectsAvailable);
    void onCsrFinished(int outcome, const QString &message, const QString &pem);

    void forgetLogin();
    bool usbPresent(qulonglong slot, const QString &serial) const;
    QString expectedSerial(qulonglong slot) const;

    QVariantList m_tokens;
    bool m_tokensVerified = false;
    QString m_targetSerial;
    qulonglong m_targetSlot = 0;
    bool m_targetNfc = false;
    QString m_nfcWarning;
    QString m_cachedSerial;
    QVariantList m_usbObjects;
    QLibrary m_library;
    QFunctionPointer m_getFunctionList = nullptr;
    // Vendor-расширения Рутокена (dlsym напрямую): честный остаток попыток PIN и
    // смена метки токена без переинициализации.
    QFunctionPointer m_exGetTokenInfoExtended = nullptr;
    QFunctionPointer m_exSetTokenName = nullptr;
    QFunctionPointer m_exUnblockUserPin = nullptr;
    QFunctionPointer m_exPkcs7Sign = nullptr;
    QFunctionPointer m_exFreeBuffer = nullptr;
    QFuture<void> m_task;
    bool m_busy = false;
    int m_outcome = 0;
    QString m_result;
    bool m_objectsAvailable = false;
    QVariantList m_objects;

    // Запомненный вход (USB). PIN хранится в UTF-8 и обнуляется при сбросе.
    QByteArray m_cachedPin;
    qulonglong m_cachedSlot = 0;
    bool m_loggedIn = false;
    // Ожидающий вход: PIN кэшируется только при успехе (проверяется в onFinished).
    QByteArray m_pendingPin;
    qulonglong m_pendingSlot = 0;
    bool m_pendingIsLogin = false;

    // PEM последнего сформированного запроса на сертификат (CSR).
    QString m_lastCsr;

    // Логически подключённый NFC-токен: дескриптор и снимок объектов.
    QVariantMap m_nfcToken;
    QVariantList m_nfcObjects;
    QVariantList m_nfcCryptoProCertificates;
    QVariantList m_nfcCryptoProContainers;
    bool m_nfcAuthenticated = false;
    // Серийники логически отключённых USB-токенов (скрыты до переподключения).
    QStringList m_suppressedUsb;
    // Текущая операция изменила пользовательский PIN → при успехе сбросить кэш входа.
    bool m_invalidateUserPin = false;
};

#endif // TOKENSESSION_H
