TARGET = ru.codeagent43824.rutokentestapp

CONFIG += \
    auroraapp

QT += dbus concurrent network multimedia

# Версия приложения приходит из rpm/*.spec (%build: APP_VERSION=%{version}-%{release}),
# поэтому показанная версия всегда равна версии пакета. Вне rpmbuild — "dev".
isEmpty(APP_VERSION): APP_VERSION = dev
DEFINES += APP_VERSION=\\\"$$APP_VERSION\\\"

PKGCONFIG += \

SOURCES += \
    src/appsettings.cpp \
    src/main.cpp \
    src/cryptoprosession.cpp \
    src/der.cpp \
    src/diagnostics.cpp \
    src/exportfile.cpp \
    src/pkcs11_certimport.cpp \
    src/pkcs11_cms.cpp \
    src/pkcs11_csr.cpp \
    src/pkcs11_errors.cpp \
    src/pkcs11_guard.cpp \
    src/pkcs11_keygen.cpp \
    src/pkcs11_objects.cpp \
    src/pkcs11_query.cpp \
    src/pkcs11_tokens.cpp \
    src/tokensession.cpp \
    src/tokenwatcher.cpp \

HEADERS += \
    src/appsettings.h \
    src/der.h \
    src/diagnostics.h \
    src/exportfile.h \
    src/cryptopro_capi_minimal.h \
    src/cryptoprosession.h \
    src/pkcs11_certimport.h \
    src/pkcs11_cms.h \
    src/pkcs11_csr.h \
    src/pkcs11_errors.h \
    src/pkcs11_guard.h \
    src/pkcs11_keygen.h \
    src/pkcs11_minimal.h \
    src/pkcs11_objects.h \
    src/pkcs11_query.h \
    src/pkcs11_tokens.h \
    src/tokensession.h \
    src/tokenwatcher.h \

DISTFILES += \
    rpm/ru.codeagent43824.rutokentestapp.spec \
    README.md \

# Короткие звуки соединения/рассоединения по NFC (проигрываются через
# QtMultimedia SoundEffect; см. qml/pages/Feedback.qml).
sounds.files = \
    sounds/nfc-connect.wav \
    sounds/nfc-disconnect.wav
sounds.path = /usr/share/$${TARGET}/sounds
INSTALLS += sounds

AURORAAPP_ICONS = 86x86 108x108 128x128 172x172

CONFIG += auroraapp_i18n

TRANSLATIONS += \
    translations/ru.codeagent43824.rutokentestapp.ts \
    translations/ru.codeagent43824.rutokentestapp-ru.ts \
