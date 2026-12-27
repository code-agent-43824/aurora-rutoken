import QtQuick 2.0
import Sailfish.Silica 1.0

// Создание ключевого контейнера КриптоПро на выбранном устройстве (v1.3).
// Пользователь задаёт имя и алгоритм, вводит PIN-код, после чего в отдельном
// helper-процессе создаётся контейнер и генерируется НЕЭКСПОРТИРУЕМАЯ ключевая
// пара. При сбое после создания контейнера backend откатывает только его.
//
// Выбора режима носителя на экране НЕТ намеренно. Принудительный выбор режима
// у КриптоПро задаётся параметром `PP_CARRIER_TYPES`, числовых значений
// которого пока нет (см. docs/OBJECT_MODEL.md), а без него выбор был бы
// имитацией: провайдер всё равно создаёт контейнер в режиме PKCS#11. Пока
// решение владельца — всегда создавать его и лишнего на экране не показывать.
Page {
    id: page
    objectName: "cryptoProContainerPage"
    allowedOrientations: Orientation.All

    // Считыватель устройства, на котором создаём контейнер, и экран объектов,
    // к которому возвращаемся по правилу навигации после создания.
    property string readerName: ""
    property string deviceLabel: ""
    property var objectsPage: null
    // "USB" — операция идёт прямо отсюда; "NFC" — через мастер поднесения.
    property string connection: "USB"

    // 80 — ГОСТ-2012/256, 81 — ГОСТ-2012/512, 75 — ГОСТ-2001. Создавать можно
    // только теми провайдерами, которыми приложение читает: иначе получился бы
    // контейнер, которого оно само не покажет. Выключенные в настройках
    // провайдеры остаются в списке неактивными — видно, что они есть.
    // Порядок обязан совпадать с порядком пунктов меню: по нему выставляется
    // currentIndex.
    readonly property var providerTypes: [80, 81, 75]

    property int providerType: 80
    property bool attempted: false
    property int scanBeforeWrite: -1
    property bool readingKeys: false
    property string deviceError: ""
    property bool returnedToList: false
    // NFC: мастер завершился успехом — возвращаемся к списку, когда форма снова
    // станет активной (пока мастер сверху, pageStack трогать нельзя).
    property bool pendingReturn: false

    // Читаем список-свойство, а не Q_INVOKABLE: только у свойства есть сигнал
    // изменения, по которому QML пересчитает привязку.
    function providerEnabled(type) {
        var list = appSettings.cryptoProProviderTypes
        for (var i = 0; i < list.length; ++i) {
            if (list[i] === type)
                return true
        }
        return false
    }

    function indexOfType(type) {
        var index = page.providerTypes.indexOf(type)
        return index < 0 ? 0 : index
    }

    // Ранее выбранный провайдер мог быть выключен в настройках, поэтому форма
    // открывается на первом разрешённом варианте.
    Component.onCompleted: {
        if (!page.providerEnabled(page.providerType))
            page.providerType = appSettings.firstEnabledProviderType()
        algorithmBox.currentIndex = page.indexOfType(page.providerType)
    }

    function suggestedName() {
        // Имя должно быть уникальным на устройстве; время даёт простую основу.
        return "rutoken-" + Qt.formatDateTime(new Date(), "yyyyMMdd-hhmmss")
    }

    function goToList() {
        if (page.returnedToList)
            return
        page.returnedToList = true
        if (page.objectsPage)
            page.objectsPage.containerMessage = cryptoProSession.createResult
        pageStack.pop()
    }

    function start() {
        if (cryptoProSession.createBusy)
            return
        var name = nameField.text.trim()
        if (name.length === 0)
            name = page.suggestedName()
        if (page.connection === "NFC") {
            // По NFC — через мастер (взять устройство → PIN → поднести →
            // создание). PIN-код спрашивает мастер, поэтому здесь его не просим.
            var wiz = pageStack.push(Qt.resolvedUrl("NfcConnectPage.qml"), {
                operation: "cpcontainer",
                cpContainerName: name,
                cpProviderType: page.providerType
            })
            wiz.finishedOk.connect(function() { page.pendingReturn = true })
            return
        }
        var pad = pageStack.push(Qt.resolvedUrl("PinPadPage.qml"), {
            heading: qsTr("User PIN"),
            subtitle: page.deviceLabel.length > 0 ? page.deviceLabel : qsTr("Rutoken"),
            acceptText: qsTr("Create")
        })
        pad.entered.connect(function(pin) {
            if (!tokenSession.usbReaderSelected(page.readerName)) {
                page.deviceError = qsTr("Reconnect the selected device.")
                return
            }
            page.deviceError = ""
            page.scanBeforeWrite = cryptoProSession.scanSerial
            page.attempted = true
            cryptoProSession.createContainer(page.readerName, name,
                                             page.providerType, pin)
        })
    }

    // Чтение CAPI запускает CryptoProSession. Вход USB сохраняется,
    // поэтому после чтения CAPI обновляем также ключи PKCS#11.
    function finishUsb() {
        if (page.status !== PageStatus.Active || !page.attempted || page.returnedToList
                || cryptoProSession.createBusy || cryptoProSession.createOutcome !== 1
                || cryptoProSession.busy || cryptoProSession.scanSerial === page.scanBeforeWrite
                || tokenSession.busy)
            return
        if (!page.readingKeys && tokenSession.loggedIn) {
            page.readingKeys = true
            tokenSession.refreshUsbObjects()
            if (tokenSession.busy)
                return
        }
        page.goToList()
    }

    Connections {
        target: cryptoProSession
        onChanged: page.finishUsb()
    }
    Connections {
        target: tokenSession
        onChanged: page.finishUsb()
    }
    onStatusChanged: {
        if (status === PageStatus.Active && page.pendingReturn)
            page.goToList()
        else
            page.finishUsb()
    }

    SilicaFlickable {
        anchors.fill: parent
        contentHeight: col.height + Theme.paddingLarge

        Column {
            id: col
            width: parent.width
            spacing: Theme.paddingMedium

            PageHeader {
                title: qsTr("New CryptoPro container")
                description: page.deviceLabel.length > 0 ? page.deviceLabel : qsTr("Rutoken")
            }

            TextField {
                id: nameField
                width: parent.width
                label: qsTr("Container name")
                placeholderText: page.suggestedName()
                inputMethodHints: Qt.ImhNoAutoUppercase | Qt.ImhNoPredictiveText
                EnterKey.iconSource: "image://theme/icon-m-enter-close"
                EnterKey.onClicked: focus = false
            }

            ComboBox {
                id: algorithmBox
                width: parent.width
                label: qsTr("Algorithm")
                description: qsTr("Providers switched off in the settings are shown but cannot be selected")
                // Пункты перечислены явно: Silica ComboBox сопоставляет
                // currentIndex с детьми меню по порядку, и лишний Repeater
                // среди них сбил бы нумерацию. Выключенный пункт остаётся на
                // месте и виден, просто приглушён и не нажимается.
                menu: ContextMenu {
                    MenuItem {
                        text: qsTr("GOST R 34.10-2012 (256)")
                        enabled: page.providerEnabled(80)
                        opacity: enabled ? 1.0 : 0.4
                        onClicked: page.providerType = 80
                    }
                    MenuItem {
                        text: qsTr("GOST R 34.10-2012 (512)")
                        enabled: page.providerEnabled(81)
                        opacity: enabled ? 1.0 : 0.4
                        onClicked: page.providerType = 81
                    }
                    MenuItem {
                        text: qsTr("GOST R 34.10-2001")
                        enabled: page.providerEnabled(75)
                        opacity: enabled ? 1.0 : 0.4
                        onClicked: page.providerType = 75
                    }
                }
            }

            Label {
                x: Theme.horizontalPageMargin
                width: parent.width - 2 * Theme.horizontalPageMargin
                wrapMode: Text.Wrap
                text: qsTr("The private key is generated inside the device and is not exportable. If generation fails, the app attempts to remove the container. Check the device after an interruption.")
                color: Theme.secondaryColor
                font.pixelSize: Theme.fontSizeExtraSmall
            }

            Button {
                anchors.horizontalCenter: parent.horizontalCenter
                text: cryptoProSession.createBusy ? qsTr("Creating…") : qsTr("Create container")
                enabled: !cryptoProSession.createBusy && !cryptoProSession.busy && !tokenSession.busy
                         && page.providerEnabled(page.providerType)
                onClicked: page.start()
            }

            BusyIndicator {
                anchors.horizontalCenter: parent.horizontalCenter
                running: cryptoProSession.createBusy
                visible: cryptoProSession.createBusy
                size: BusyIndicatorSize.Medium
            }

            Label {
                x: Theme.horizontalPageMargin
                width: parent.width - 2 * Theme.horizontalPageMargin
                wrapMode: Text.Wrap
                horizontalAlignment: Text.AlignHCenter
                textFormat: Text.PlainText
                visible: page.deviceError.length > 0 || (page.attempted && !cryptoProSession.createBusy
                         && cryptoProSession.createOutcome !== 0)
                text: page.deviceError || cryptoProSession.createResult
                color: cryptoProSession.createOutcome === 1 ? "#4caf50" : "#f44336"
                font.pixelSize: Theme.fontSizeSmall
            }
        }

        VerticalScrollDecorator {}
    }
}
