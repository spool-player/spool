import QtQuick
import QtQuick.Layouts
import "../theme"

Item {
    id: root

    Component.onCompleted: InputLatency.noteDelegate("menu_row", 1)
    Component.onDestruction: InputLatency.noteDelegate("menu_row", -1)

    property string label: ""
    property string detailObjectName: ""
    property string detail: ""
    // A sentence worth reading whole may take more lines, and the row grows.
    property int detailLines: 1
    property string iconName: ""
    property bool checked: false
    // Whether being checked means anything here, for a screen reader.
    property bool checkable: checked
    property bool section: false
    // Something that cannot be taken back, set apart from its neighbours.
    property bool destructive: false
    property bool highlighted: false
    // The remote's and the mouse's selection. A finger points at nothing
    // between touches, so it is shown its press instead.
    property bool selectionShown: highlighted && Metrics.keyboardFocusActive
    property bool actionable: true
    property bool pointerActivationEnabled: true
    // A hold can still open the same menu when a tap would do something new.
    property var holdKey
    property int labelElide: Text.ElideRight
    // Rows are sized for a remote by default. A pointer opens the same menu as
    // a dropdown beside its button, where that scale reads as oversized and
    // costs the width the labels need.
    property bool compact: false
    // How high the row is drawn. It grows for a finger and for wrapped text,
    // whoever asks for how much.
    property int rowHeight: Metrics.scaled(compact ? (detail.length > 0 ? 44 : 36) : detail.length > 0 ? 54 : 46)
    property int minimumRowHeight: Metrics.touchTargetPx
    property string checkIconName: "done"
    property bool stepperVisible: false
    property bool stepperEnabled: true
    property string stepperText: ""
    property string stepperEditText: stepperText
    property bool stepperEditable: false
    property bool stepperDigits: false
    property bool stepperInvalid: false

    Accessible.role: section ? Accessible.StaticText : Accessible.MenuItem
    Accessible.name: label
    Accessible.description: detail
    Accessible.focusable: !section && actionable
    Accessible.focused: highlighted
    Accessible.checkable: !section && checkable
    Accessible.checked: Accessible.checkable && checked
    Accessible.onPressAction: if (tap.enabled)
                                  root.activated()

    signal activated
    signal held
    signal hovered
    signal decreaseRequested
    signal increaseRequested
    signal stepperAccepted(string text)

    readonly property real textHeight: detailLines > 1 ? textColumn.implicitHeight + Metrics.scaled(20) : 0
    readonly property real baseRowHeight: section ? Metrics.scaled(34) : Math.max(minimumRowHeight, rowHeight,
                                                                                  textHeight)
    // Room for a finger; the row may be higher than that for its insets.
    readonly property real stepperButtonWidth: Math.max(Math.min(minimumRowHeight, 52), Metrics.scaled(root.compact ? 34 :
                                                                                                                      44))
    readonly property real stepperControlHeight: Math.max(minimumRowHeight, stepperButtonWidth)
    readonly property real stepperPillHeight: Math.max(minimumRowHeight - Metrics.scaled(8), Metrics.scaled(compact ? 26 :
                                                                                                                      34))
    readonly property real stepperValueWidth: {
        if (stepperDigits)
            return stepperButtonWidth
        const label = Math.ceil(stepperValueLabel.implicitWidth) + Metrics.scaled(16)
        return Math.max(Metrics.scaled(compact ? 54 : 68), stepperEditable ? Metrics.touchTargetPx : label)
    }
    readonly property real stepperTotalWidth: root.stepperVisible ? stepperButtonWidth * 2 + stepperValueWidth : 0
    readonly property bool stepperStacked: {
        if (!stepperVisible || width <= 0)
            return false
        const iconWidth = iconName.length > 0 ? Metrics.scaled(compact ? 30 : 38) : 0
        const labelWidth = Math.max(Metrics.scaled(120), rowLabel.implicitWidth + Metrics.scaled(10))
        return stepperTotalWidth + iconWidth + labelWidth + Metrics.scaled(20) > width
    }

    width: parent ? parent.width : Metrics.scaled(320)
    // Keep padding inside each delegate: adjacent rows share an edge, not a
    // dead strip. Explicit row heights must still respect the touch minimum.
    implicitHeight: stepperStacked ? baseRowHeight + stepperControlHeight + Metrics.scaled(4) : baseRowHeight

    AppText {
        anchors.left: parent.left
        anchors.right: parent.right
        anchors.verticalCenter: parent.verticalCenter
        visible: root.section
        text: root.label
        color: Theme.textMuted
        font.pixelSize: Metrics.metaSizePx
        font.weight: Font.DemiBold
        maximumLineCount: 1
        elide: Text.ElideRight
    }

    Rectangle {
        objectName: "menuRowSeparator"
        anchors.left: parent.left
        anchors.right: parent.right
        height: 1
        visible: root.destructive
        color: Theme.border
    }

    Rectangle {
        id: rowBackground
        objectName: "menuRowBackground"
        anchors.fill: parent
        anchors.topMargin: Metrics.scaled(1)
        anchors.bottomMargin: Metrics.scaled(1)
        visible: !root.section
        radius: Theme.radiusSmall
        color: root.selectionShown ? Theme.focusedFill : (hover.hovered && root.actionable) || tap.showPressed
                                     ? Theme.bgHover : "transparent"
        border.width: root.selectionShown ? Theme.hoverBorderWidth : 0
        border.color: Theme.accent
        antialiasing: true
    }

    GridLayout {
        anchors.fill: parent
        anchors.leftMargin: Metrics.scaled(10)
        anchors.rightMargin: Metrics.scaled(10)
        anchors.topMargin: root.stepperStacked ? Metrics.scaled(4) : 0
        anchors.bottomMargin: root.stepperStacked ? Metrics.scaled(4) : 0
        visible: !root.section
        columns: root.stepperStacked ? 1 : 2
        columnSpacing: Metrics.scaled(root.compact ? 8 : 10)
        rowSpacing: Metrics.scaled(2)

        RowLayout {
            Layout.fillWidth: true
            Layout.alignment: Qt.AlignVCenter
            spacing: Metrics.scaled(root.compact ? 8 : 10)

            MaterialIcon {
                visible: root.iconName.length > 0
                Layout.preferredWidth: Metrics.scaled(root.compact ? 22 : 28)
                Layout.preferredHeight: width
                name: root.iconName
                iconSize: Metrics.scaled(root.compact ? 18 : 22)
                iconColor: root.destructive ? Theme.errorText : root.selectionShown ? Theme.accent : root.actionable
                                                                                      ? Theme.textSecondary :
                                                                                        Theme.textMuted
            }

            ColumnLayout {
                id: textColumn
                Layout.fillWidth: true
                spacing: Metrics.scaled(1)

                AppText {
                    id: rowLabel
                    Layout.fillWidth: true
                    text: root.label
                    color: root.destructive ? Theme.errorText : root.actionable || root.highlighted ? Theme.textPrimary :
                                                                                                      Theme.textSecondary
                    font.pixelSize: root.compact ? Metrics.metaSizePx + 2 : Metrics.bodySizePx + Metrics.scaled(2)
                    font.weight: root.selectionShown ? Font.DemiBold : Font.Medium
                    maximumLineCount: 1
                    elide: root.labelElide
                }
                SecondaryText {
                    objectName: root.detailObjectName
                    Layout.fillWidth: true
                    visible: root.detail.length > 0
                    text: root.detail
                    color: root.actionable ? Theme.textSecondary : Theme.textMuted
                    font.pixelSize: root.compact ? Metrics.metaSizePx + 1 : Metrics.metaSizePx + Metrics.scaled(1)
                    maximumLineCount: root.detailLines
                    wrapMode: root.detailLines > 1 ? Text.Wrap : Text.NoWrap
                    elide: Text.ElideRight
                }
            }

            MaterialIcon {
                id: checkIcon
                objectName: "menuRowCheckIcon"
                visible: root.checked && root.checkIconName.length > 0
                Layout.preferredWidth: Metrics.scaled(24)
                Layout.preferredHeight: width
                name: root.checkIconName
                iconSize: Metrics.scaled(21)
                iconColor: Theme.accent
            }
        }

        // TODO(ui): every menu row builds this stepper (two buttons and a field) though few show one; count the
        // objects on the playback settings page and build it only where stepperVisible.
        RowLayout {
            id: stepperRow
            objectName: "menuRowStepper"
            visible: root.stepperVisible
            Layout.alignment: root.stepperStacked ? (Qt.AlignRight | Qt.AlignVCenter) : Qt.AlignVCenter
            spacing: 0

            Item {
                id: minusButton
                objectName: "menuRowStepperDecrease"
                Layout.preferredWidth: root.stepperButtonWidth
                Layout.minimumWidth: root.stepperButtonWidth
                Layout.minimumHeight: root.minimumRowHeight
                Layout.preferredHeight: root.stepperStacked ? root.stepperControlHeight : root.baseRowHeight

                Rectangle {
                    anchors.centerIn: parent
                    width: parent.width - Metrics.scaled(4)
                    height: root.stepperPillHeight
                    radius: Theme.radiusSmall
                    color: (minusHover.hovered || minusTap.showPressed) && root.stepperEnabled ? Theme.bgHover :
                                                                                                 Theme.bgPanel
                    border.width: Theme.hoverBorderWidth
                    border.color: root.stepperEnabled ? Theme.borderStrong : Theme.border
                }

                AppText {
                    anchors.centerIn: parent
                    text: "−"
                    color: root.stepperEnabled ? Theme.textPrimary : Theme.textDisabled
                    font.pixelSize: root.compact ? Metrics.bodySizePx : Metrics.titleSizePx
                    font.weight: Font.DemiBold
                }
                TouchTapHandler {
                    id: minusTap
                    enabled: root.stepperEnabled
                    onActivated: root.decreaseRequested()
                }
                HoverHandler {
                    id: minusHover
                    enabled: root.stepperEnabled
                }
            }

            Rectangle {
                id: stepperValueBox
                objectName: "menuRowStepperValue"
                Layout.preferredWidth: root.stepperValueWidth
                Layout.minimumWidth: root.stepperValueWidth
                Layout.preferredHeight: root.stepperStacked ? root.stepperControlHeight : root.baseRowHeight
                radius: Theme.radiusSmall
                color: stepperInput.activeFocus ? Theme.bgPanel : "transparent"
                border.width: root.stepperInvalid ? Theme.focusBorderWidth : 0
                border.color: Theme.errorText

                SecondaryText {
                    id: stepperValueLabel
                    objectName: "menuRowStepperLabel"
                    anchors.centerIn: parent
                    visible: !root.stepperEditable
                    text: root.stepperText
                    color: root.stepperEnabled ? Theme.textPrimary : Theme.textSecondary
                    font.pixelSize: root.compact ? Metrics.metaSizePx + 2 : Metrics.bodySizePx + Metrics.scaled(2)
                    font.weight: Font.DemiBold
                    horizontalAlignment: Text.AlignHCenter
                    verticalAlignment: Text.AlignVCenter
                }

                TextInput {
                    id: stepperInput
                    objectName: "menuRowStepperInput"
                    anchors.fill: parent
                    visible: root.stepperEditable
                    enabled: root.stepperEnabled
                    inputMethodHints: root.stepperDigits ? Qt.ImhDigitsOnly : Qt.ImhFormattedNumbersOnly
                    Binding on text {
                        when: !stepperInput.activeFocus && !root.stepperInvalid
                        value: root.stepperEditText
                        restoreMode: Binding.RestoreNone
                    }
                    onTextEdited: if (root.stepperDigits)
                                      root.stepperAccepted(text)
                    color: root.stepperInvalid ? Theme.errorText : root.stepperEnabled ? Theme.textPrimary :
                                                                                         Theme.textSecondary

                    selectionColor: Theme.accent
                    selectedTextColor: Theme.textPrimary
                    font.family: Typography.sans
                    font.hintingPreference: Typography.sansHinting
                    font.pixelSize: root.compact ? Metrics.metaSizePx + 2 : Metrics.bodySizePx + Metrics.scaled(2)
                    font.weight: Font.Normal
                    horizontalAlignment: Text.AlignHCenter
                    verticalAlignment: Text.AlignVCenter
                    selectByMouse: true
                    validator: RegularExpressionValidator {
                        regularExpression: root.stepperDigits ? /[0-9]{0,2}/ : /[0-9.]*/
                    }
                    onActiveFocusChanged: if (activeFocus)
                                              selectAll()
                    TapHandler {
                        enabled: root.stepperDigits
                        onTapped: {
                            root.activated()
                            stepperInput.forceActiveFocus()
                            stepperInput.selectAll()
                        }
                    }
                    function submit() {
                        root.stepperAccepted(text)
                        if (!root.stepperInvalid)
                            focus = false
                    }
                    Keys.onReturnPressed: submit()
                    Keys.onEnterPressed: submit()
                }
            }

            Item {
                id: plusButton
                objectName: "menuRowStepperIncrease"
                Layout.preferredWidth: root.stepperButtonWidth
                Layout.minimumWidth: root.stepperButtonWidth
                Layout.minimumHeight: root.minimumRowHeight
                Layout.preferredHeight: root.stepperStacked ? root.stepperControlHeight : root.baseRowHeight

                Rectangle {
                    anchors.centerIn: parent
                    width: parent.width - Metrics.scaled(4)
                    height: root.stepperPillHeight
                    radius: Theme.radiusSmall
                    color: (plusHover.hovered || plusTap.showPressed) && root.stepperEnabled ? Theme.bgHover :
                                                                                               Theme.bgPanel
                    border.width: Theme.hoverBorderWidth
                    border.color: root.stepperEnabled ? Theme.borderStrong : Theme.border
                }

                AppText {
                    anchors.centerIn: parent
                    text: "+"
                    color: root.stepperEnabled ? Theme.textPrimary : Theme.textDisabled
                    font.pixelSize: root.compact ? Metrics.bodySizePx : Metrics.titleSizePx
                    font.weight: Font.DemiBold
                }
                TouchTapHandler {
                    id: plusTap
                    enabled: root.stepperEnabled
                    onActivated: root.increaseRequested()
                }
                HoverHandler {
                    id: plusHover
                    enabled: root.stepperEnabled
                }
            }
        }
    }

    RowHoverHandler {
        id: hover
        // Qt hovers whatever a finger lands on, which would leave the row
        // selected after the finger has scrolled away.
        enabled: root.actionable && !root.section && Metrics.keyboardFocusActive
        onPointed: root.hovered()
    }
    TouchTapHandler {
        id: tap
        enabled: root.pointerActivationEnabled && root.actionable && !root.section && (!root.stepperVisible
                                                                                       || root.stepperDigits)
        onActivated: root.activated()
        longPressThreshold: Metrics.longPressSeconds
        // A finger that stopped a coasting list holds nothing yet.
        property var pressedHoldKey
        onPressedChanged: if (pressed)
                              pressedHoldKey = root.holdKey
        onLongPressed: {
            // The delegate can move away while the finger stays still.
            if (scrolling || !root.contains(root.mapFromItem(null, point.scenePosition)))
                return
            if (pressedHoldKey === undefined ? sameActivation() : pressedHoldKey === root.holdKey)
                root.held()
        }
    }
}
