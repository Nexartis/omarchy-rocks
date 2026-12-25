import QtQuick
import QtQuick.Layouts
import OmarchyUI
import Omarchy.UI 1.0 as KitUI

// Scoped Omarchy OS Agent Permission Grant & Agents/Trust Inspector sheet.
// Follows ~/.config/omarchy/defaults/agent by default or lets the operator pin
// any installed harness, inspect the local daemon / $OMARCHY_MESH_SOCK /
// Privacy Shield, review signed agents.d/bezz.json, and revoke rg_ grants.
ModalSheet {
    id: root

    title: root.activeTab === "trust"
           ? qsTr("Agents & Trust")
           : qsTr("Bezz OS Agent permissions")
    subtitle: root.activeTab === "trust"
              ? qsTr("Local daemon sockets, Privacy Shield, A2A agent card & runtime grants")
              : qsTr("Follows your Omarchy default agent or any installed harness with zero API keys")
    iconName: "shield"
    sheetWidth: 560

    property string activeTab: "permissions" // "permissions" | "trust"
    property bool scopeAcp: false
    property bool scopeMcp: false
    property bool scopeTelemetry: false
    property bool scopeSafeWrites: false
    readonly property bool hasScopes: scopeAcp || scopeMcp || scopeTelemetry || scopeSafeWrites
    property string selectedMode: "observe"
    property string selectedHarness: "auto"
    property string selectedModel: ""

    function openOnTab(tab) {
        activeTab = (tab === "trust") ? "trust" : "permissions"
        open()
    }

    function resetChoices() {
        const saved = bezz.consentGranted ? bezz.consent : null
        selectedHarness = saved ? bezz.preferredHarness : "auto"
        selectedModel = saved ? saved.preferredModel : ""
        selectedMode = saved ? saved.defaultMode : "observe"
        scopeAcp = saved !== null && saved.scopeOsAgentAcp === true
        scopeMcp = saved !== null && saved.scopeExternalMcpRegister === true
        scopeTelemetry = saved !== null && saved.scopeLiveTelemetrySpotlight === true
        scopeSafeWrites = saved !== null && saved.scopeSafeLocalWrites === true
    }

    onAboutToShow: {
        bezz.refreshHost()
        bezz.refreshTrustState()
        resetChoices()
    }

    Connections {
        target: bezz
        function onConsentChanged() { root.resetChoices() }
    }

    // Top segmented tab switcher: Permissions | Agents & Trust
    Rectangle {
        Layout.fillWidth: true
        implicitHeight: 34
        radius: theme.controlRadius > 0 ? theme.controlRadius : 8
        color: theme.surface2
        border.width: 1
        border.color: theme.hairline

        RowLayout {
            anchors.fill: parent
            anchors.margins: 3
            spacing: 3

            Repeater {
                model: [
                    { key: "permissions", label: qsTr("Permissions") },
                    { key: "trust",       label: qsTr("Agents & Trust") }
                ]

                Rectangle {
                    required property var modelData
                    readonly property bool active: root.activeTab === modelData.key
                    Layout.fillWidth: true
                    Layout.fillHeight: true
                    radius: theme.controlRadius > 0 ? Math.max(4, theme.controlRadius - 2) : 6
                    color: active ? theme.accent : "transparent"

                    RowLayout {
                        anchors.centerIn: parent
                        spacing: 6

                        Text {
                            textFormat: Text.PlainText
                            text: modelData.label
                            font.family: Tokens.sansFamily
                            font.pixelSize: Tokens.fontBodySmall
                            font.weight: active ? Font.DemiBold : Font.Medium
                            color: active ? theme.accentForeground : theme.secondaryText
                        }

                        Rectangle {
                            visible: modelData.key === "trust" && (bezz.privacyShieldActive || bezz.activeGrants.length > 0)
                            implicitWidth: 7
                            implicitHeight: 7
                            radius: 3.5
                            color: bezz.privacyShieldActive ? theme.warningColor : theme.successColor
                        }
                    }

                    MouseArea {
                        anchors.fill: parent
                        cursorShape: Qt.PointingHandCursor
                        onClicked: {
                            root.activeTab = modelData.key
                            if (modelData.key === "trust")
                                bezz.refreshTrustState()
                        }
                    }
                }
            }
        }
    }

    // =========================================================================
    // TAB 1: OS Agent Permissions & Harness Configuration
    // =========================================================================
    ColumnLayout {
        visible: root.activeTab === "permissions"
        Layout.fillWidth: true
        spacing: Tokens.spaceMd

        // Detected host capability pills (wraps gracefully on narrow tiles)
        Flow {
            Layout.fillWidth: true
            spacing: 6

            PillBadge {
                text: bezz.hostInfo.isOmarchy ? "OMARCHY AGENT OS" : "OS AGENT BRIDGE"
                variant: "accent"
            }

            PillBadge {
                visible: (bezz.hostInfo.defaultAgent || "").length > 0
                text: "OS: " + (bezz.hostInfo.defaultAgent || "")
                variant: "mono"
            }

            PillBadge {
                visible: bezz.hostInfo.ytDlpAvailable === true
                text: "yt-dlp"
                variant: "mono"
            }

            PillBadge {
                visible: (bezz.hostInfo.dictationBackend || "").length > 0
                text: bezz.hostInfo.dictationBackend || ""
                variant: "mono"
            }
        }

        // Agent harness picker (Follow OS Default or explicit installed harness)
        ColumnLayout {
            visible: root.scopeAcp
            Layout.fillWidth: true
            spacing: 6

            Text {
                textFormat: Text.PlainText
                text: qsTr("Agent harness")
                font.family: Tokens.sansFamily
                font.pixelSize: Tokens.fontBodySmall
                font.weight: Font.Medium
                color: theme.secondaryText
            }

            Flickable {
                Layout.fillWidth: true
                implicitHeight: 32
                contentWidth: harnessRow.implicitWidth
                contentHeight: 32
                clip: true

                Row {
                    id: harnessRow
                    objectName: "harnessRow"
                    spacing: 6

                    Repeater {
                        model: bezz.availableHarnesses

                        Rectangle {
                            required property var modelData
                            readonly property bool active: root.selectedHarness === modelData.id

                            height: 30
                            width: hLbl.implicitWidth + 22
                            radius: theme.controlRadius > 0 ? theme.controlRadius : 8
                            color: active ? theme.accent : (hArea.containsMouse ? theme.surfaceRaised : theme.surface2)
                            border.width: active ? 0 : 1
                            border.color: theme.hairline

                            Text {
                                id: hLbl
                                anchors.centerIn: parent
                                textFormat: Text.PlainText
                                text: modelData.label
                                font.family: Tokens.sansFamily
                                font.pixelSize: Tokens.fontCaption
                                font.weight: active ? Font.DemiBold : Font.Medium
                                color: active ? theme.accentForeground : theme.secondaryText
                            }

                            MouseArea {
                                id: hArea
                                anchors.fill: parent
                                hoverEnabled: true
                                cursorShape: Qt.PointingHandCursor
                                onClicked: root.selectedHarness = modelData.id
                            }
                        }
                    }
                }
            }
        }

        // Optional live model picker (populated from ACP availableModels or omarchy-local-ai)
        ColumnLayout {
            visible: root.scopeAcp && bezz.availableModels.length > 0
            Layout.fillWidth: true
            spacing: 6

            Text {
                textFormat: Text.PlainText
                text: qsTr("Preferred model")
                font.family: Tokens.sansFamily
                font.pixelSize: Tokens.fontBodySmall
                font.weight: Font.Medium
                color: theme.secondaryText
            }

            Flickable {
                Layout.fillWidth: true
                implicitHeight: 30
                contentWidth: modelRow.implicitWidth
                contentHeight: 30
                clip: true

                Row {
                    id: modelRow
                    objectName: "modelRow"
                    spacing: 6

                    Repeater {
                        model: bezz.availableModels

                        Rectangle {
                            required property var modelData
                            readonly property bool active: root.selectedModel === modelData.modelId

                            height: 28
                            width: mLbl.implicitWidth + 20
                            radius: theme.controlRadius > 0 ? theme.controlRadius : 8
                            color: active ? theme.accentSoft : (mArea.containsMouse ? theme.surfaceRaised : theme.surface2)
                            border.width: 1
                            border.color: active ? theme.accent : theme.hairline

                            Text {
                                id: mLbl
                                anchors.centerIn: parent
                                textFormat: Text.PlainText
                                text: modelData.name || modelData.modelId
                                font.family: Tokens.monoFamily
                                font.pixelSize: 11
                                font.weight: active ? Font.DemiBold : Font.Normal
                                color: active ? theme.accent : theme.secondaryText
                            }

                            MouseArea {
                                id: mArea
                                anchors.fill: parent
                                hoverEnabled: true
                                cursorShape: Qt.PointingHandCursor
                                onClicked: root.selectedModel = modelData.modelId
                            }
                        }
                    }
                }
            }
        }

        ToggleRow {
            objectName: "bezzAllowAcp"
            Layout.fillWidth: true
            title: qsTr("In-app Co-Drive via OS Agent")
            description: qsTr("Run Bezz with your selected Omarchy agent (ACP or headless CLI)")
            checked: root.scopeAcp
            onToggled: function(v) { root.scopeAcp = v }
        }

        ToggleRow {
            objectName: "bezzAllowMcp"
            Layout.fillWidth: true
            title: qsTr("Register live Omarchy Rocks MCP server")
            description: qsTr("Registers `omarchy-rocks --mcp-bridge` over AF_UNIX mcp.sock (TCP loopback disabled by default)")
            checked: root.scopeMcp
            onToggled: function(v) { root.scopeMcp = v }
        }

        ToggleRow {
            objectName: "bezzAllowTelemetry"
            Layout.fillWidth: true
            title: qsTr("Live guide & playback awareness")
            description: qsTr("Share active channel and watch history locally with Bezz (instant Take the Wheel)")
            checked: root.scopeTelemetry
            onToggled: function(v) { root.scopeTelemetry = v }
        }

        ToggleRow {
            objectName: "bezzAllowWrites"
            Layout.fillWidth: true
            title: qsTr("Safe local channel building")
            description: qsTr("Search open connectors, build smart channels, and tune local playback")
            checked: root.scopeSafeWrites
            onToggled: function(v) { root.scopeSafeWrites = v }
        }

        // Startup authority mode selector (stacks cleanly on narrow quarter-tiles)
        GridLayout {
            visible: root.hasScopes
            Layout.fillWidth: true
            columns: root.width < 480 ? 1 : 2
            columnSpacing: Tokens.spaceMd
            rowSpacing: Tokens.spaceSm

            Text {
                Layout.fillWidth: true
                textFormat: Text.PlainText
                text: qsTr("Startup authority")
                font.family: Tokens.sansFamily
                font.pixelSize: Tokens.fontBodySmall
                color: theme.secondaryText
            }

            Rectangle {
                Layout.fillWidth: root.width < 480
                Layout.preferredWidth: root.width < 480 ? -1 : 240
                implicitHeight: 32
                radius: theme.controlRadius > 0 ? theme.controlRadius : 8
                color: theme.surface2
                border.width: 1
                border.color: theme.hairline

                RowLayout {
                    anchors.fill: parent
                    anchors.margins: 3
                    spacing: 3

                    Repeater {
                        model: [
                            { key: "observe", label: qsTr("Observe") },
                            { key: "codrive", label: qsTr("Co-Drive") },
                            { key: "autopilot", label: qsTr("Autopilot") }
                        ]

                        Rectangle {
                            required property var modelData
                            readonly property bool active: root.selectedMode === modelData.key
                            objectName: "bezzMode-" + modelData.key
                            activeFocusOnTab: true
                            Accessible.role: Accessible.RadioButton
                            Accessible.name: modelData.label
                            Accessible.checked: active
                            Accessible.onPressAction: root.selectedMode = modelData.key
                            Keys.onSpacePressed: root.selectedMode = modelData.key
                            Keys.onReturnPressed: root.selectedMode = modelData.key
                            border.width: activeFocus ? 1 : 0
                            border.color: active ? theme.accentForeground : theme.accent
                            Layout.fillWidth: true
                            Layout.fillHeight: true
                            radius: theme.controlRadius > 0 ? Math.max(4, theme.controlRadius - 2) : 6
                            color: active ? theme.accent : "transparent"

                            Text {
                                anchors.centerIn: parent
                                textFormat: Text.PlainText
                                text: modelData.label
                                font.family: Tokens.sansFamily
                                font.pixelSize: Tokens.fontCaption
                                font.weight: active ? Font.DemiBold : Font.Medium
                                color: active ? theme.accentForeground : theme.secondaryText
                            }

                            MouseArea {
                                anchors.fill: parent
                                cursorShape: Qt.PointingHandCursor
                                onClicked: root.selectedMode = modelData.key
                            }
                        }
                    }
                }
            }
        }

        Flow {
            Layout.fillWidth: true
            Layout.topMargin: Tokens.spaceSm
            spacing: Tokens.spaceSm

            ActionButton {
                objectName: "bezzRevoke"
                visible: bezz.consentGranted
                variant: "danger"
                text: qsTr("Revoke")
                onClicked: {
                    bezz.revokeOsAgent()
                    root.close()
                }
            }

            ActionButton {
                objectName: "bezzLocalOnly"
                variant: root.hasScopes ? "ghost" : "primary"
                text: qsTr("Local curator only")
                onClicked: {
                    bezz.setLocalOnly()
                    root.close()
                }
            }

            ActionButton {
                objectName: "bezzGrant"
                enabled: root.hasScopes
                variant: "primary"
                iconName: "check"
                text: bezz.consentGranted ? qsTr("Update Grant") : qsTr("Connect Agent")
                onClicked: {
                    bezz.grantOsAgent(root.selectedMode, root.scopeAcp, root.scopeMcp,
                                      root.scopeTelemetry, root.scopeSafeWrites,
                                      root.selectedHarness, root.selectedModel)
                    root.close()
                }
            }
        }
    }

    // =========================================================================
    // TAB 2: Agents & Trust Inspector (Omarchy.UI 1.0 components & tokens)
    // =========================================================================
    ColumnLayout {
        id: agentsTrustTab
        objectName: "agentsTrustSection"
        visible: root.activeTab === "trust"
        Layout.fillWidth: true
        spacing: KitUI.Tokens.spaceSm

        // 1. Single-Owner Daemon & AF_UNIX Transport Card
        KitUI.GlassPanel {
            Layout.fillWidth: true
            implicitHeight: daemonCol.implicitHeight + 20
            elevated: false
            cornerRadius: KitUI.Tokens.radiusRow
            fillColor: KitUI.Tokens.surface1
            borderColor: bezz.daemonRunning ? KitUI.Tokens.accentGlow : KitUI.Tokens.hairline

            ColumnLayout {
                id: daemonCol
                anchors.fill: parent
                anchors.margins: 10
                spacing: 4

                RowLayout {
                    Layout.fillWidth: true
                    spacing: 8

                    Text {
                        Layout.fillWidth: true
                        textFormat: Text.PlainText
                        text: qsTr("Local Daemon")
                        font.family: KitUI.Tokens.sansFamily
                        font.pixelSize: KitUI.Tokens.fontBodySmall
                        font.weight: Font.DemiBold
                        color: KitUI.Tokens.foreground
                    }

                    KitUI.PillBadge {
                        text: bezz.daemonRunning ? qsTr("RUNNING") : qsTr("STANDBY")
                        variant: bezz.daemonRunning ? "live" : "standby"
                        pulsing: bezz.daemonRunning
                    }

                    KitUI.PillBadge {
                        text: bezz.loopbackTcpEnabled ? qsTr("TCP ON") : qsTr("TCP OFF")
                        variant: bezz.loopbackTcpEnabled ? "ocme" : "mono"
                    }
                }

                Text {
                    Layout.fillWidth: true
                    textFormat: Text.PlainText
                    text: bezz.daemonStatusText + " · acp.sock · mcp.sock · control.sock"
                    font.family: KitUI.Tokens.monoFamily
                    font.pixelSize: KitUI.Tokens.fontCaption
                    color: KitUI.Tokens.mutedText
                    elide: Text.ElideRight
                }
            }
        }

        // 2. Mesh ($OMARCHY_MESH_SOCK) & Privacy Shield Card
        KitUI.GlassPanel {
            Layout.fillWidth: true
            implicitHeight: meshCol.implicitHeight + 20
            elevated: false
            cornerRadius: KitUI.Tokens.radiusRow
            fillColor: KitUI.Tokens.surface1
            borderColor: bezz.privacyShieldActive ? KitUI.Tokens.warningColor : KitUI.Tokens.hairline

            ColumnLayout {
                id: meshCol
                anchors.fill: parent
                anchors.margins: 10
                spacing: 4

                RowLayout {
                    Layout.fillWidth: true
                    spacing: 6

                    Text {
                        Layout.fillWidth: true
                        textFormat: Text.PlainText
                        text: qsTr("Omarchy Mesh & Privacy Shield")
                        font.family: KitUI.Tokens.sansFamily
                        font.pixelSize: KitUI.Tokens.fontBodySmall
                        font.weight: Font.DemiBold
                        color: KitUI.Tokens.foreground
                    }

                    KitUI.PillBadge {
                        text: bezz.privacyShieldActive
                              ? qsTr("SHIELD ACTIVE")
                              : (bezz.meshConnected ? qsTr("CONNECTED") : qsTr("STANDBY"))
                        variant: bezz.privacyShieldActive ? "ocme" : (bezz.meshConnected ? "did" : "standby")
                    }

                    KitUI.PillBadge {
                        text: (bezz.privacyEffectiveTier || "standard").toUpperCase()
                        variant: "mono"
                    }
                }

                RowLayout {
                    Layout.fillWidth: true
                    spacing: 8

                    Text {
                        Layout.fillWidth: true
                        textFormat: Text.PlainText
                        text: bezz.privacyShieldActive
                              ? qsTr("MPRIS2 metadata redacted to Private Session")
                              : (bezz.meshSocketPath.length > 0 ? bezz.meshSocketPath : qsTr("No active Privacy Shield lock"))
                        font.family: bezz.privacyShieldActive ? KitUI.Tokens.sansFamily : KitUI.Tokens.monoFamily
                        font.pixelSize: KitUI.Tokens.fontCaption
                        color: bezz.privacyShieldActive ? KitUI.Tokens.warningColor : KitUI.Tokens.mutedText
                        elide: Text.ElideMiddle
                    }

                    KitUI.ActionButton {
                        objectName: "privacyShieldToggleBtn"
                        variant: bezz.privacyShieldActive ? "danger" : "primary"
                        text: bezz.privacyShieldActive ? qsTr("Disable Shield") : qsTr("Enable Shield")
                        implicitHeight: 26
                        leftPadding: 10
                        rightPadding: 10
                        onClicked: {
                            if (bezz.privacyShieldActive)
                                bezz.disablePrivacyShield()
                            else
                                bezz.enablePrivacyShield("local_only", "operator_toggle")
                        }
                    }

                    KitUI.ActionButton {
                        variant: "subtle"
                        text: qsTr("Refresh")
                        implicitHeight: 26
                        leftPadding: 10
                        rightPadding: 10
                        onClicked: bezz.refreshTrustState()
                    }
                }

                Text {
                    visible: (bezz.privacyShieldError || "").length > 0
                    Layout.fillWidth: true
                    textFormat: Text.PlainText
                    text: bezz.privacyShieldError
                    font.family: KitUI.Tokens.sansFamily
                    font.pixelSize: KitUI.Tokens.fontCaption
                    color: KitUI.Tokens.warningColor
                    wrapMode: Text.WordWrap
                }
            }
        }

        // 3. Static agents.d/bezz.json & RFC 8785 Signed A2A Card
        KitUI.GlassPanel {
            Layout.fillWidth: true
            implicitHeight: cardCol.implicitHeight + 20
            elevated: false
            cornerRadius: KitUI.Tokens.radiusRow
            fillColor: KitUI.Tokens.surface1
            borderColor: KitUI.Tokens.hairline

            ColumnLayout {
                id: cardCol
                anchors.fill: parent
                anchors.margins: 10
                spacing: 4

                RowLayout {
                    Layout.fillWidth: true
                    spacing: 6

                    Text {
                        Layout.fillWidth: true
                        textFormat: Text.PlainText
                        text: qsTr("Signed A2A & ACP Manifest")
                        font.family: KitUI.Tokens.sansFamily
                        font.pixelSize: KitUI.Tokens.fontBodySmall
                        font.weight: Font.DemiBold
                        color: KitUI.Tokens.foreground
                    }

                    KitUI.PillBadge {
                        text: bezz.agentCardSummary.signatureVerified ? qsTr("VERIFIED") : qsTr("UNSIGNED")
                        variant: bezz.agentCardSummary.signatureVerified ? "did" : "standby"
                    }

                    KitUI.PillBadge {
                        visible: Boolean(bezz.agentCardSummary.pqcSigned)
                        text: "ML-DSA-65"
                        variant: "showrunner"
                    }
                }

                Text {
                    Layout.fillWidth: true
                    textFormat: Text.PlainText
                    text: "agents.d/bezz.json · Ed25519 "
                          + (bezz.agentCardSummary.fingerprint || "—")
                          + " · " + String(bezz.agentCardSummary.skillsCount || 0) + " skills"
                    font.family: KitUI.Tokens.monoFamily
                    font.pixelSize: KitUI.Tokens.fontCaption
                    color: KitUI.Tokens.mutedText
                    elide: Text.ElideRight
                }
            }
        }

        // 4. Active rg_ Attenuated Runtime Grants (1-click Revoke)
        KitUI.GlassPanel {
            Layout.fillWidth: true
            implicitHeight: grantsCol.implicitHeight + 20
            elevated: false
            cornerRadius: KitUI.Tokens.radiusRow
            fillColor: KitUI.Tokens.surface1
            borderColor: KitUI.Tokens.hairline

            ColumnLayout {
                id: grantsCol
                anchors.fill: parent
                anchors.margins: 10
                spacing: 6

                RowLayout {
                    Layout.fillWidth: true
                    spacing: 8

                    Text {
                        Layout.fillWidth: true
                        textFormat: Text.PlainText
                        text: qsTr("Active Runtime Grants (%1)").arg(bezz.activeGrants.length)
                        font.family: KitUI.Tokens.sansFamily
                        font.pixelSize: KitUI.Tokens.fontBodySmall
                        font.weight: Font.DemiBold
                        color: KitUI.Tokens.foreground
                    }

                    KitUI.ActionButton {
                        objectName: "mintGrantBtn"
                        variant: "subtle"
                        text: qsTr("Mint Grant")
                        implicitHeight: 26
                        leftPadding: 10
                        rightPadding: 10
                        onClicked: bezz.mintLocalRuntimeGrant("mcp.sock", "mcp:read", "T1", "bezz-session")
                    }
                }

                Text {
                    visible: bezz.activeGrants.length === 0
                    Layout.fillWidth: true
                    textFormat: Text.PlainText
                    text: qsTr("No active attenuated runtime grants")
                    font.family: KitUI.Tokens.sansFamily
                    font.pixelSize: KitUI.Tokens.fontCaption
                    color: KitUI.Tokens.mutedText
                }

                Repeater {
                    model: bezz.activeGrants.slice(0, 4)

                    RowLayout {
                        required property var modelData
                        readonly property string expiryLabel: {
                            const exp = Number(modelData.expires_at_ms || 0)
                            if (exp <= 0)
                                return ""
                            const remSec = Math.max(0, Math.floor((exp - Date.now()) / 1000))
                            if (remSec >= 3600)
                                return " · " + Math.floor(remSec / 3600) + "h"
                            if (remSec >= 60)
                                return " · " + Math.floor(remSec / 60) + "m"
                            return " · " + remSec + "s"
                        }
                        Layout.fillWidth: true
                        spacing: 6

                        KitUI.PillBadge {
                            text: modelData.trust_tier || "T1"
                            variant: "mono"
                        }

                        Text {
                            Layout.fillWidth: true
                            textFormat: Text.PlainText
                            text: (modelData.subject_id || "mcp.sock")
                                  + " · " + ((modelData.scopes || []).join(", "))
                                  + " (" + String(modelData.grant_id || "").slice(0, 12) + ")"
                                  + parent.expiryLabel
                            font.family: KitUI.Tokens.monoFamily
                            font.pixelSize: KitUI.Tokens.fontCaption
                            color: KitUI.Tokens.secondaryText
                            elide: Text.ElideRight
                        }

                        KitUI.ActionButton {
                            objectName: "revokeGrantBtn"
                            variant: "danger"
                            text: qsTr("Revoke")
                            implicitHeight: 24
                            leftPadding: 8
                            rightPadding: 8
                            onClicked: bezz.revokeRuntimeGrant(modelData.grant_id)
                        }
                    }
                }

                Text {
                    visible: bezz.activeGrants.length > 4
                    Layout.fillWidth: true
                    textFormat: Text.PlainText
                    text: qsTr("+%1 more").arg(bezz.activeGrants.length - 4)
                    font.family: KitUI.Tokens.monoFamily
                    font.pixelSize: KitUI.Tokens.fontCaption
                    color: KitUI.Tokens.mutedText
                }
            }
        }
    }
}
