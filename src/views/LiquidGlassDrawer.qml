import QtQuick
import QtQuick.Controls
import QtQuick.Layouts
import "../OmarchyUI"

// Unified Liquid Glass Side Panel (Docked inside rightPanelSlot in Full App Mode).
//
// Consolidates ALL discovery and channel management into 3 clean, zero-duplication tabs:
//   1. Explorer — Contextual "Now -> Network" explorer (merges Ecosystem + In Broadcast + TV Guide
//                 + live OCME Network peeking without interrupting current playback!)
//   2. Channels — Unified OCME Network + My Playlists (Smart/Local) + Community Hub
//   3. Bezz AI  — Embedded Bezz AI VJ co-drive (via BezzRail host)
Item {
    id: root

    property Item backdropSource: null
    property bool open: false
    property bool docked: true
    property bool panelScrolls: false
    property real viewportBottom: height
    property bool bottomDocked: false
    property string activeTab: "explorer" // "explorer" | "channels" | "bezz"
    property bool pinned: false
    property bool showLinkedPlaylists: false
    readonly property var linkedPlaylistsRef: (typeof linkedPlaylists !== "undefined" ? linkedPlaylists : null)
    property real rightOffset: 0
    property int drawerWidth: Math.min(372, Math.max(240, parent ? parent.width : 360))

    // Non-destructive channel peek state for the Unified Explorer:
    // empty string = anchored to currently playing channel; non-empty = inspecting another OCME channel.
    property string inspectedChannelId: ""
    property string explorerSubView: "lineup" // "lineup" | "guide"
    property string channelsSubTab: "ocme"    // "ocme" | "vault" | "playlists" | "community"
    property string expandedCommunityId: ""
    property bool showDidDetails: false
    property string pendingFocusTarget: ""

    // The common controls take 176 px and yield 56 px of padding and gaps.
    // Local videos add the search field, one gap and a 44 px row. Linked
    // playlists need a full card including both actions, even during playback.
    readonly property bool vaultActive: docked && activeTab === "channels" && channelsSubTab === "vault"
    readonly property int minimumLinkedRowHeight: 80
    readonly property real linkedRowHeight: linkedList.currentItem ? linkedList.currentItem.implicitHeight : minimumLinkedRowHeight
    readonly property real vaultNaturalHeight: 176 + (showLinkedPlaylists ? linkedRowHeight : 38 + 8 + 44)
                                               + (vaultStatus.visible ? vaultStatus.implicitHeight + shareVaultCol.spacing : 0)
    readonly property int vaultSpacingBudget: showLinkedPlaylists ? 56 : 72
    readonly property real minimumVaultHeight: vaultActive ? vaultNaturalHeight - vaultSpacingBudget : 0
    readonly property real vaultCompression: vaultActive
        ? Math.max(0, Math.min(1, (vaultNaturalHeight - height) / vaultSpacingBudget)) : 0

    function vaultSpace(normal, minimum) {
        return normal - Math.ceil((normal - minimum) * vaultCompression)
    }

    readonly property bool hovered: drawerHover.hovered
    readonly property bool typingActive: root.open && (playlistSearchField.activeFocusField
                                                       || communitySearchField.activeFocusField
                                                       || vaultSearchField.activeFocusField
                                                       || (activeTab === "bezz" && bezzEmbedded.inputFocused))

    // Resolved inspected channel snapshot (reactive to directory + guide updates)
    readonly property string effectiveChannelId: inspectedChannelId.length > 0
                                                 ? inspectedChannelId
                                                 : backend.currentChannelId
    readonly property bool peekingOtherChannel: inspectedChannelId.length > 0
                                                && inspectedChannelId !== backend.currentChannelId

    readonly property var inspectedDetails: {
        // Touch reactive dependencies so live updates refresh the inspected channel immediately.
        const _dep1 = backend.ocmeChannels.length
        const _dep2 = backend.liveShowTitle
        const _dep3 = backend.liveProgress
        const _dep4 = backend.scheduleSlots.length
        const _dep5 = backend.currentChannelId
        void _dep1; void _dep2; void _dep3; void _dep4; void _dep5
        return backend.channelDetails(effectiveChannelId) || ({})
    }

    readonly property bool inspectedIsOcme: {
        if (peekingOtherChannel) {
            const k = inspectedDetails.kind || ""
            return k === "mvc" || k === "ocme"
        }
        return backend.currentIsOcme
    }

    readonly property var activeShowrunner: {
        if (peekingOtherChannel)
            return inspectedDetails.showrunner || ({})
        return backend.liveShowrunner || ({})
    }

    readonly property var activeCreators: {
        if (peekingOtherChannel)
            return inspectedDetails.creators || []
        return backend.liveCreators || []
    }

    readonly property var activeProgramItems: {
        if (peekingOtherChannel)
            return inspectedDetails.programItems || []
        return backend.liveProgramItems || []
    }

    readonly property var activeScheduleSlots: {
        if (peekingOtherChannel)
            return inspectedDetails.scheduleSlots || []
        return backend.scheduleSlots || []
    }

    readonly property var activeOriginAliases: inspectedDetails.originAliases || []
    readonly property bool hasInspectedAccent: hasValidHexAccent(inspectedDetails.accentColor)
    readonly property color inspectedAccent: resolveAccentColor(inspectedDetails.accentColor, theme.accent)

    function hasValidHexAccent(hex) {
        const raw = hex ? String(hex).trim() : ""
        return /^#(?:[0-9a-fA-F]{3}|[0-9a-fA-F]{6}|[0-9a-fA-F]{8})$/.test(raw)
    }

    function resolveAccentColor(hex, fallback) {
        const raw = hex ? String(hex).trim() : ""
        if (/^#(?:[0-9a-fA-F]{3}|[0-9a-fA-F]{6})$/.test(raw))
            return Qt.color(raw)
        if (/^#[0-9a-fA-F]{8}$/.test(raw))
            return Qt.color(raw.slice(0, 7))
        return fallback
    }

    signal closeRequested()
    signal togglePinRequested()
    signal tabSelected(string tabId)
    signal openShareVideoRequested()
    signal openUploadVaultVideoRequested(string filePath)
    signal openPlaylistEditorRequested(string channelId)
    signal openSharePlaylistRequested(string channelId)
    signal openAddPlaylistRequested()
    signal openConsentRequested()
    signal openEnrollRequested()

    function inspectChannel(localId) {
        inspectedChannelId = localId || ""
        showDidDetails = false
        if (inspectedChannelId.length > 0)
            backend.prefetchChannelSchedule(inspectedChannelId)
    }

    function resetPeekToPlaying() {
        inspectedChannelId = ""
        showDidDetails = false
    }

    function focusBezzInput() {
        pendingFocusTarget = "bezz"
        focusDelayTimer.restart()
    }

    function focusChannelsSearch() {
        channelsSubTab = "playlists"
        pendingFocusTarget = "playlists"
        focusDelayTimer.restart()
    }

    Timer {
        id: focusDelayTimer
        interval: 60
        repeat: false
        onTriggered: {
            if (!root.open)
                return
            if (root.pendingFocusTarget === "bezz" && root.activeTab === "bezz")
                bezzEmbedded.focusPrompt()
            else if (root.pendingFocusTarget === "playlists" && root.activeTab === "channels")
                playlistSearchField.focusInput()
            root.pendingFocusTarget = ""
        }
    }

    function fmtDuration(sec) {
        const s = Math.max(0, Math.round(sec || 0))
        const m = Math.floor(s / 60)
        const r = s % 60
        return m + ":" + (r < 10 ? ("0" + r) : String(r))
    }

    onOpenChanged: {
        backend.setDiscoveryPanelOpen(open)
        if (open) {
            if (activeTab === "channels" && channelsSubTab === "community" && backend.communityPlaylists.length === 0)
                backend.refreshCommunityPlaylists("", "", "", false, "trending")
            if (activeTab === "bezz")
                focusBezzInput()
        } else {
            focusDelayTimer.stop()
            pendingFocusTarget = ""
            playlistSearchField.clearFocus()
            communitySearchField.clearFocus()
            vaultSearchField.clearFocus()
        }
    }

    onActiveTabChanged: {
        if (open && activeTab === "bezz")
            focusBezzInput()
        if (open && activeTab === "channels" && channelsSubTab === "community" && backend.communityPlaylists.length === 0)
            backend.refreshCommunityPlaylists("", "", "", false, "trending")
    }

    GlassPanel {
        id: drawerCard
        anchors.top: parent.top
        anchors.bottom: parent.bottom
        anchors.left: root.docked ? parent.left : undefined
        anchors.right: parent.right
        anchors.topMargin: root.docked ? 0 : 14
        anchors.bottomMargin: root.docked ? 0 : 14
        anchors.rightMargin: root.docked ? 0 : (root.open ? root.rightOffset : -(root.drawerWidth + 32))
        width: root.docked ? parent.width : root.drawerWidth
        backdropSource: root.docked ? null : root.backdropSource
        cornerRadius: root.docked ? 0 : 16
        elevated: !root.docked
        liquidRim: !root.docked
        rimOpacity: theme.light ? 0.42 : 0.18
        blurAmount: 0.76
        backdropBlurMax: 48
        backdropSaturation: 0.28
        fillColor: root.docked
                   ? theme.panelBg
                   : Qt.rgba(theme.glassFillStrong.r, theme.glassFillStrong.g, theme.glassFillStrong.b, 0.86)
        borderColor: root.docked ? "transparent" : (root.pinned ? theme.accent : theme.accentGlow)
        opacity: root.docked ? 1.0 : (root.open ? 1.0 : 0.0)
        visible: root.docked ? root.visible : (opacity > 0.01)

        Behavior on anchors.rightMargin {
            enabled: !root.docked
            NumberAnimation { duration: Tokens.animMs(340); easing.type: Easing.OutExpo }
        }
        Behavior on opacity {
            enabled: !root.docked
            NumberAnimation { duration: Tokens.chromeTransitionMs; easing.type: Easing.OutCubic }
        }

        // Crisp 1px divider border in docked mode (left edge when side-by-side; top edge when portrait-stacked)
        Rectangle {
            visible: root.docked && !root.bottomDocked
            anchors.left: parent.left
            anchors.top: parent.top
            anchors.bottom: parent.bottom
            width: 1
            color: theme.hairline
            z: 4
        }
        Rectangle {
            visible: root.docked && root.bottomDocked
            anchors.left: parent.left
            anchors.right: parent.right
            anchors.top: parent.top
            height: 1
            color: theme.hairline
            z: 4
        }

        HoverHandler {
            id: drawerHover
            blocking: false
        }

        // Prevent stage click-through and wheel-volume leakage behind the drawer
        MouseArea {
            anchors.fill: parent
            z: 0
            onClicked: function(mouse) { mouse.accepted = true }
        }
        WheelHandler {
            enabled: !root.panelScrolls
            acceptedDevices: PointerDevice.Mouse | PointerDevice.TouchPad
            onWheel: function(event) { event.accepted = true }
        }

        ColumnLayout {
            anchors.fill: parent
            spacing: 0
            z: 2

            // =============================================================
            // DRAWER TOP BAR: Docked Section Header (Full App) OR 3 Tabs (Floating) + Pin + Close
            // =============================================================
            Item {
                Layout.fillWidth: true
                implicitHeight: root.docked ? root.vaultSpace(40, 30) : (drawerCard.width < 320 ? 42 : 48)

                RowLayout {
                    anchors.fill: parent
                    anchors.leftMargin: drawerCard.width < 320 ? 8 : 12
                    anchors.rightMargin: drawerCard.width < 320 ? 8 : 10
                    spacing: 6

                    // Single-row docked section header when TopChromeBar already renders the 3 tabs
                    RowLayout {
                        visible: root.docked
                        Layout.fillWidth: true
                        Layout.minimumWidth: 0
                        spacing: 8

                        Icon {
                            name: root.activeTab === "explorer"
                                  ? "compass"
                                  : (root.activeTab === "channels" ? "tv" : "sparkles")
                            size: 14
                            color: theme.accentBright
                        }

                        Text {
                            Layout.fillWidth: true
                            Layout.minimumWidth: 0
                            textFormat: Text.PlainText
                            text: root.activeTab === "explorer"
                                  ? qsTr("Explorer")
                                  : (root.activeTab === "channels" ? qsTr("Channels") : qsTr("Bezz AI"))
                            font.family: Tokens.sansFamily
                            font.pixelSize: 12
                            font.weight: Font.DemiBold
                            color: theme.foreground
                            elide: Text.ElideRight
                        }
                    }

                    Rectangle {
                        visible: !root.docked
                        implicitHeight: 30
                        implicitWidth: tabPillRow.implicitWidth + 6
                        radius: 10
                        color: theme.surface1
                        border.width: 1
                        border.color: theme.hairline

                        RowLayout {
                            id: tabPillRow
                            anchors.centerIn: parent
                            spacing: 2

                            Repeater {
                                model: [
                                    { id: "explorer", icon: "compass",  label: qsTr("Explorer") },
                                    { id: "channels", icon: "tv",       label: qsTr("Channels") },
                                    { id: "bezz",     icon: "sparkles", label: qsTr("Bezz AI") }
                                ]

                                Rectangle {
                                    required property var modelData
                                    readonly property bool sel: root.activeTab === modelData.id
                                    readonly property bool compactTabs: drawerCard.width < 316
                                    implicitHeight: 24
                                    implicitWidth: compactTabs ? 32 : (tLbl.implicitWidth + 18)
                                    radius: 7
                                    color: sel ? theme.accentSoft : (tMouse.containsMouse ? theme.surface2 : "transparent")
                                    border.width: sel ? 1 : 0
                                    border.color: sel ? theme.accent : "transparent"
                                    Behavior on color { ColorAnimation { duration: 130 } }

                                    Icon {
                                        visible: compactTabs
                                        anchors.centerIn: parent
                                        name: modelData.icon
                                        size: 13
                                        color: sel ? theme.accentBright : theme.mutedText
                                    }

                                    Text {
                                        id: tLbl
                                        visible: !compactTabs
                                        anchors.centerIn: parent
                                        textFormat: Text.PlainText
                                        text: modelData.label
                                        font.family: Tokens.sansFamily
                                        font.pixelSize: 11
                                        font.weight: sel ? Font.DemiBold : Font.Medium
                                        color: sel ? theme.foreground : theme.mutedText
                                    }

                                    MouseArea {
                                        id: tMouse
                                        anchors.fill: parent
                                        hoverEnabled: true
                                        cursorShape: Qt.PointingHandCursor
                                        onClicked: root.tabSelected(modelData.id)
                                    }
                                }
                            }
                        }
                    }

                    Item {
                        visible: !root.docked
                        Layout.fillWidth: true
                    }

                    IconButton {
                        objectName: "channelDrawerPin"
                        iconName: "pin"
                        iconSize: 13
                        buttonSize: 26
                        circular: true
                        active: root.pinned
                        tooltip: root.pinned ? qsTr("Unpin drawer") : qsTr("Pin drawer open")
                        onClicked: root.togglePinRequested()
                    }

                    IconButton {
                        objectName: "channelDrawerClose"
                        iconName: "close"
                        iconSize: 13
                        buttonSize: 26
                        circular: true
                        tooltip: qsTr("Close (Esc)")
                        onClicked: root.closeRequested()
                    }
                }

                Rectangle {
                    anchors.left: parent.left
                    anchors.right: parent.right
                    anchors.bottom: parent.bottom
                    height: 1
                    color: theme.hairline
                }
            }

            // =============================================================
            // TAB 1: UNIFIED "NOW -> NETWORK" EXPLORER
            // Merges Now Playing + Showrunner House + Featured Creators +
            // Broadcast Lineup / Weekly TV Guide + Explore Entire OCME Network
            // =============================================================
            Flickable {
                visible: root.activeTab === "explorer"
                Layout.fillWidth: true
                Layout.fillHeight: true
                contentWidth: width
                contentHeight: explorerCol.implicitHeight + 24
                clip: true
                boundsBehavior: Flickable.StopAtBounds
                ScrollBar.vertical: ScrollBar { policy: ScrollBar.AsNeeded; width: 4 }

                ColumnLayout {
                    id: explorerCol
                    width: parent.width - 24
                    anchors.horizontalCenter: parent.horizontalCenter
                    anchors.top: parent.top
                    anchors.topMargin: 12
                    spacing: 14

                    // Return-to-Playing breadcrumb when peeking another channel!
                    Rectangle {
                        visible: root.peekingOtherChannel
                        Layout.fillWidth: true
                        implicitHeight: 32
                        radius: 8
                        color: theme.accentSoft
                        border.width: 1
                        border.color: theme.accentGlow

                        RowLayout {
                            anchors.fill: parent
                            anchors.leftMargin: 10
                            anchors.rightMargin: 8
                            spacing: 6

                            Text {
                                Layout.fillWidth: true
                                textFormat: Text.PlainText
                                text: qsTr("← Playing: %1").arg(backend.currentDisplayNumber.length > 0
                                                                ? (backend.currentDisplayNumber + " · " + backend.currentTitle)
                                                                : backend.currentTitle)
                                font.family: Tokens.sansFamily
                                font.pixelSize: 11
                                font.weight: Font.Medium
                                color: theme.accentBright
                                elide: Text.ElideRight

                                MouseArea {
                                    anchors.fill: parent
                                    cursorShape: Qt.PointingHandCursor
                                    onClicked: root.resetPeekToPlaying()
                                }
                            }

                            Rectangle {
                                visible: !!(root.inspectedDetails.playable) && root.inspectedDetails.channelMode !== "test"
                                implicitHeight: 22
                                implicitWidth: watchNowLbl.implicitWidth + 14
                                radius: 6
                                color: theme.accent

                                Text {
                                    id: watchNowLbl
                                    anchors.centerIn: parent
                                    textFormat: Text.PlainText
                                    text: qsTr("Watch")
                                    font.family: Tokens.sansFamily
                                    font.pixelSize: 10
                                    font.weight: Font.DemiBold
                                    color: theme.accentForeground
                                }

                                MouseArea {
                                    anchors.fill: parent
                                    cursorShape: Qt.PointingHandCursor
                                    onClicked: {
                                        backend.tuneChannelById(root.inspectedChannelId)
                                        root.resetPeekToPlaying()
                                    }
                                }
                            }
                        }
                    }

                    // 1. CONTEXTUAL ANCHOR: NOW PLAYING / INSPECTING HERO CARD
                    ColumnLayout {
                        Layout.fillWidth: true
                        spacing: 6

                        RowLayout {
                            Layout.fillWidth: true
                            Text {
                                textFormat: Text.PlainText
                                text: root.peekingOtherChannel ? qsTr("EXPLORING CHANNEL") : qsTr("NOW PLAYING")
                                font.family: Tokens.monoFamily
                                font.pixelSize: 9
                                font.weight: Font.DemiBold
                                font.letterSpacing: 0.8
                                color: theme.mutedText
                            }
                            Item { Layout.fillWidth: true }
                            Text {
                                textFormat: Text.PlainText
                                text: {
                                    const num = root.inspectedDetails.displayNumber || backend.currentDisplayNumber || ""
                                    const isTestOrStandby = root.inspectedIsOcme
                                                            && (!(root.inspectedDetails.playable) || root.inspectedDetails.channelMode === "test")
                                    const live = !isTestOrStandby && !!(root.inspectedDetails.live)
                                    const stateLbl = isTestOrStandby ? qsTr("STANDBY") : (live ? qsTr("LIVE") : qsTr("ON DEMAND"))
                                    return (num.length > 0 ? (num + " · ") : "") + stateLbl
                                }
                                font.family: Tokens.monoFamily
                                font.pixelSize: 9
                                font.weight: Font.DemiBold
                                color: (root.inspectedDetails.live && root.inspectedDetails.channelMode !== "test")
                                       ? Tokens.liveGreen : theme.accentBright
                            }
                        }

                        Rectangle {
                            Layout.fillWidth: true
                            implicitHeight: nowHeroRow.implicitHeight + 18
                            radius: 12
                            color: Qt.rgba(1, 1, 1, 0.045)
                            border.width: 1
                            border.color: root.hasInspectedAccent
                                          ? Qt.rgba(root.inspectedAccent.r, root.inspectedAccent.g, root.inspectedAccent.b, 0.36)
                                          : Qt.rgba(1, 1, 1, 0.09)

                            RowLayout {
                                id: nowHeroRow
                                anchors.fill: parent
                                anchors.margins: 9
                                spacing: 10

                                Rectangle {
                                    implicitWidth: 52
                                    implicitHeight: 52
                                    radius: 8
                                    color: theme.surface1
                                    border.width: 1
                                    border.color: Qt.rgba(1, 1, 1, 0.08)
                                    clip: true

                                    CrossfadeImage {
                                        anchors.fill: parent
                                        source: (root.inspectedDetails.thumbnailUrl || root.inspectedDetails.posterUrl || backend.liveArtworkUrl || "")
                                    }

                                    Text {
                                        anchors.centerIn: parent
                                        visible: !(root.inspectedDetails.thumbnailUrl || root.inspectedDetails.posterUrl || backend.liveArtworkUrl)
                                        textFormat: Text.PlainText
                                        text: root.inspectedDetails.displayNumber || "TV"
                                        font.family: Tokens.monoFamily
                                        font.pixelSize: 11
                                        font.weight: Font.Bold
                                        color: theme.accentBright
                                    }
                                }

                                ColumnLayout {
                                    Layout.fillWidth: true
                                    Layout.minimumWidth: 0
                                    spacing: 2

                                    Text {
                                        Layout.fillWidth: true
                                        textFormat: Text.PlainText
                                        text: (root.inspectedDetails.liveShowTitle && root.inspectedDetails.liveShowTitle.length > 0)
                                              ? root.inspectedDetails.liveShowTitle
                                              : (root.inspectedDetails.title || backend.currentTitle)
                                        font.family: Tokens.sansFamily
                                        font.pixelSize: 13
                                        font.weight: Font.DemiBold
                                        color: theme.foreground
                                        elide: Text.ElideRight
                                    }

                                    Text {
                                        Layout.fillWidth: true
                                        textFormat: Text.PlainText
                                        text: {
                                            if (root.inspectedDetails.liveTrackTitle && root.inspectedDetails.liveTrackTitle.length > 0)
                                                return root.inspectedDetails.liveTrackTitle
                                            if (!root.peekingOtherChannel && backend.currentIsSmart && backend.currentSmartTrackTitle.length > 0)
                                                return backend.currentSmartTrackTitle
                                            return root.inspectedDetails.tagline || root.inspectedDetails.title || ""
                                        }
                                        font.family: Tokens.sansFamily
                                        font.pixelSize: 11
                                        color: theme.secondaryText
                                        elide: Text.ElideRight
                                    }

                                    // Compact progress track
                                    Rectangle {
                                        visible: (root.inspectedDetails.liveProgress || 0) > 0.01
                                        Layout.fillWidth: true
                                        Layout.topMargin: 3
                                        implicitHeight: 3
                                        radius: 2
                                        color: Qt.rgba(1, 1, 1, 0.10)

                                        Rectangle {
                                            anchors.left: parent.left
                                            anchors.top: parent.top
                                            anchors.bottom: parent.bottom
                                            width: parent.width * Math.max(0, Math.min(1, root.inspectedDetails.liveProgress || 0))
                                            radius: 2
                                            color: theme.accent
                                        }
                                    }
                                }
                            }
                        }
                    }

                    // 2. SHOWRUNNER HOUSE CARD (Human-first copy, verified seal + expandable DID)
                    ColumnLayout {
                        visible: root.inspectedIsOcme && ((root.activeShowrunner.name && root.activeShowrunner.name.length > 0)
                                                          || (root.activeShowrunner.domain && root.activeShowrunner.domain.length > 0)
                                                          || (root.inspectedDetails.domain && root.inspectedDetails.domain.length > 0))
                        Layout.fillWidth: true
                        spacing: 6

                        RowLayout {
                            Layout.fillWidth: true
                            Text {
                                textFormat: Text.PlainText
                                text: qsTr("SHOWRUNNER HOUSE")
                                font.family: Tokens.monoFamily
                                font.pixelSize: 9
                                font.weight: Font.DemiBold
                                font.letterSpacing: 0.8
                                color: theme.mutedText
                            }
                            Item { Layout.fillWidth: true }
                            Text {
                                readonly property string dom: root.activeShowrunner.domain || root.inspectedDetails.domain || ""
                                visible: dom.length > 0
                                textFormat: Text.PlainText
                                text: dom + " ↗"
                                font.family: Tokens.monoFamily
                                font.pixelSize: 10
                                color: srDomMouse.containsMouse ? theme.foreground : theme.accentBright

                                MouseArea {
                                    id: srDomMouse
                                    anchors.fill: parent
                                    hoverEnabled: true
                                    cursorShape: Qt.PointingHandCursor
                                    onClicked: backend.openExternalEcosystemUrl(root.activeShowrunner.url || root.inspectedDetails.publicOrigin || "")
                                }
                            }
                        }

                        Rectangle {
                            Layout.fillWidth: true
                            implicitHeight: srBoxCol.implicitHeight + 20
                            radius: 12
                            color: Qt.rgba(1, 1, 1, 0.045)
                            border.width: 1
                            border.color: Qt.rgba(1, 1, 1, 0.09)

                            ColumnLayout {
                                id: srBoxCol
                                anchors.fill: parent
                                anchors.margins: 10
                                spacing: 8

                                RowLayout {
                                    Layout.fillWidth: true
                                    spacing: 8

                                    // Official white MVS Showrunner logo when musicvideoshow.ai is the Showrunner House
                                    Image {
                                        readonly property string srDom: (root.activeShowrunner.domain || "").toLowerCase()
                                        visible: srDom === "musicvideoshow.ai"
                                        source: "qrc:/brand/ai-music-video-show-logo-full-white.png"
                                        Layout.preferredHeight: 26
                                        Layout.maximumWidth: 118
                                        fillMode: Image.PreserveAspectFit
                                        smooth: true
                                        mipmap: true
                                    }

                                    ColumnLayout {
                                        Layout.fillWidth: true
                                        Layout.minimumWidth: 0
                                        spacing: 1

                                        Text {
                                            readonly property string srDom: (root.activeShowrunner.domain || "").toLowerCase()
                                            visible: srDom !== "musicvideoshow.ai"
                                            Layout.fillWidth: true
                                            textFormat: Text.PlainText
                                            text: root.activeShowrunner.name || root.activeShowrunner.label || root.inspectedDetails.title || ""
                                            font.family: Tokens.sansFamily
                                            font.pixelSize: 13
                                            font.weight: Font.DemiBold
                                            color: theme.foreground
                                            elide: Text.ElideRight
                                        }

                                        Text {
                                            Layout.fillWidth: true
                                            textFormat: Text.PlainText
                                            text: qsTr("Verified OCME Broadcast House")
                                            font.family: Tokens.sansFamily
                                            font.pixelSize: 10
                                            color: theme.mutedText
                                            elide: Text.ElideRight
                                        }
                                    }

                                    // Subtle Verified pill (click to inspect cryptographic DID)
                                    Rectangle {
                                        visible: !!(root.activeShowrunner.didVerified)
                                        implicitHeight: 22
                                        implicitWidth: verRow.implicitWidth + 14
                                        radius: 11
                                        color: Qt.rgba(16/255, 185/255, 129/255, 0.14)
                                        border.width: 1
                                        border.color: Qt.rgba(16/255, 185/255, 129/255, 0.35)

                                        RowLayout {
                                            id: verRow
                                            anchors.centerIn: parent
                                            spacing: 4

                                            Icon {
                                                name: "check"
                                                size: 10
                                                color: Tokens.liveGreen
                                            }
                                            Text {
                                                textFormat: Text.PlainText
                                                text: qsTr("Verified")
                                                font.family: Tokens.monoFamily
                                                font.pixelSize: 9
                                                font.weight: Font.DemiBold
                                                color: Tokens.liveGreen
                                            }
                                        }

                                        MouseArea {
                                            anchors.fill: parent
                                            cursorShape: Qt.PointingHandCursor
                                            onClicked: root.showDidDetails = !root.showDidDetails
                                        }
                                    }
                                }

                                // Expandable cryptographic DID detail (quiet by default, zero jargon clutter!)
                                Text {
                                    visible: root.showDidDetails && (root.activeShowrunner.showrunnerDid || root.activeShowrunner.siteDid || "").length > 0
                                    Layout.fillWidth: true
                                    textFormat: Text.PlainText
                                    text: root.activeShowrunner.showrunnerDid || root.activeShowrunner.siteDid || ""
                                    font.family: Tokens.monoFamily
                                    font.pixelSize: 9
                                    color: theme.mutedText
                                    wrapMode: Text.WrapAnywhere
                                }

                                // Origin alias domains (clickable pills)
                                Flow {
                                    visible: root.activeOriginAliases.length > 0
                                    Layout.fillWidth: true
                                    spacing: 5

                                    Repeater {
                                        model: root.activeOriginAliases

                                        Rectangle {
                                            required property string modelData
                                            implicitHeight: 21
                                            implicitWidth: aliasLbl.implicitWidth + 12
                                            radius: 6
                                            color: aliasMouse.containsMouse ? Qt.rgba(1, 1, 1, 0.10) : Qt.rgba(1, 1, 1, 0.04)
                                            border.width: 1
                                            border.color: Qt.rgba(1, 1, 1, 0.09)

                                            Text {
                                                id: aliasLbl
                                                anchors.centerIn: parent
                                                textFormat: Text.PlainText
                                                text: modelData.replace(/^https?:\/\//i, "")
                                                font.family: Tokens.monoFamily
                                                font.pixelSize: 9
                                                color: theme.secondaryText
                                            }

                                            MouseArea {
                                                id: aliasMouse
                                                anchors.fill: parent
                                                hoverEnabled: true
                                                cursorShape: Qt.PointingHandCursor
                                                onClicked: backend.openExternalEcosystemUrl(modelData)
                                            }
                                        }
                                    }
                                }
                            }
                        }
                    }

                    // 3. FEATURED CREATORS ON AIR (2-column Liquid Glass tiles)
                    ColumnLayout {
                        visible: root.activeCreators.length > 0
                        Layout.fillWidth: true
                        spacing: 6

                        RowLayout {
                            Layout.fillWidth: true
                            Text {
                                textFormat: Text.PlainText
                                text: qsTr("FEATURED CREATORS")
                                font.family: Tokens.monoFamily
                                font.pixelSize: 9
                                font.weight: Font.DemiBold
                                font.letterSpacing: 0.8
                                color: theme.mutedText
                            }
                            Item { Layout.fillWidth: true }
                            Text {
                                textFormat: Text.PlainText
                                text: qsTr("%1 on program").arg(root.activeCreators.length)
                                font.family: Tokens.monoFamily
                                font.pixelSize: 9
                                color: theme.mutedText
                            }
                        }

                        GridLayout {
                            Layout.fillWidth: true
                            columns: 2
                            columnSpacing: 8
                            rowSpacing: 8

                            Repeater {
                                model: root.activeCreators

                                Rectangle {
                                    required property var modelData
                                    readonly property bool hasLink: (modelData.cubiUrl || "").length > 0
                                    Layout.fillWidth: true
                                    implicitHeight: crCol.implicitHeight + 16
                                    radius: 10
                                    color: crMouse.containsMouse && hasLink ? Qt.rgba(1, 1, 1, 0.09) : Qt.rgba(1, 1, 1, 0.045)
                                    border.width: 1
                                    border.color: crMouse.containsMouse && hasLink ? theme.accentGlow : Qt.rgba(1, 1, 1, 0.08)

                                    ColumnLayout {
                                        id: crCol
                                        anchors.fill: parent
                                        anchors.margins: 8
                                        spacing: 2

                                        RowLayout {
                                            Layout.fillWidth: true
                                            spacing: 4

                                            Text {
                                                Layout.fillWidth: true
                                                textFormat: Text.PlainText
                                                text: modelData.name || ""
                                                font.family: Tokens.sansFamily
                                                font.pixelSize: 12
                                                font.weight: Font.DemiBold
                                                color: theme.foreground
                                                elide: Text.ElideRight
                                            }

                                            Text {
                                                visible: hasLink
                                                textFormat: Text.PlainText
                                                text: "↗"
                                                font.family: Tokens.monoFamily
                                                font.pixelSize: 10
                                                color: theme.accentBright
                                            }
                                        }

                                        Text {
                                            Layout.fillWidth: true
                                            textFormat: Text.PlainText
                                            text: {
                                                const parts = []
                                                if ((modelData.itemCount || 0) > 0)
                                                    parts.push(modelData.itemCount === 1 ? qsTr("1 track") : qsTr("%1 tracks").arg(modelData.itemCount))
                                                if (modelData.cubiDomain && modelData.cubiDomain.length > 0)
                                                    parts.push(modelData.cubiDomain)
                                                return parts.length > 0 ? parts.join(" · ") : qsTr("OCME Artist")
                                            }
                                            font.family: Tokens.monoFamily
                                            font.pixelSize: 9
                                            color: theme.mutedText
                                            elide: Text.ElideRight
                                        }
                                    }

                                    MouseArea {
                                        id: crMouse
                                        anchors.fill: parent
                                        hoverEnabled: true
                                        cursorShape: hasLink ? Qt.PointingHandCursor : Qt.ArrowCursor
                                        onClicked: {
                                            if (hasLink)
                                                backend.openExternalEcosystemUrl(modelData.cubiUrl)
                                        }
                                    }
                                }
                            }
                        }
                    }

                    // 4. BROADCAST LINEUP & WEEKLY TV GUIDE (Contextual Switcher)
                    ColumnLayout {
                        Layout.fillWidth: true
                        spacing: 6

                        RowLayout {
                            Layout.fillWidth: true
                            spacing: 8

                            Text {
                                textFormat: Text.PlainText
                                text: root.explorerSubView === "lineup" ? qsTr("BROADCAST LINEUP") : qsTr("TV GUIDE")
                                font.family: Tokens.monoFamily
                                font.pixelSize: 9
                                font.weight: Font.DemiBold
                                font.letterSpacing: 0.8
                                color: theme.mutedText
                            }

                            Item { Layout.fillWidth: true }

                            // Subtle inline switch: Lineup <-> Weekly Guide
                            Text {
                                textFormat: Text.PlainText
                                text: root.explorerSubView === "lineup" ? qsTr("Weekly TV Guide") : qsTr("Track Lineup")
                                font.family: Tokens.sansFamily
                                font.pixelSize: 10
                                font.weight: Font.Medium
                                color: toggleGuideMouse.containsMouse ? theme.foreground : theme.accentBright

                                MouseArea {
                                    id: toggleGuideMouse
                                    anchors.fill: parent
                                    hoverEnabled: true
                                    cursorShape: Qt.PointingHandCursor
                                    onClicked: {
                                        root.explorerSubView = (root.explorerSubView === "lineup" ? "guide" : "lineup")
                                        if (root.explorerSubView === "guide")
                                            backend.prefetchChannelSchedule(root.effectiveChannelId)
                                    }
                                }
                            }
                        }

                        // Lineup list (OCME program items OR active Smart Playlist tracks)
                        ColumnLayout {
                            visible: root.explorerSubView === "lineup"
                            Layout.fillWidth: true
                            spacing: 5

                            Repeater {
                                model: {
                                    if (!root.peekingOtherChannel && backend.currentIsSmart)
                                        return backend.currentSmartTracks || []
                                    return root.activeProgramItems
                                }

                                Rectangle {
                                    required property var modelData
                                    required property int index
                                    readonly property bool isCurrentSmart: !root.peekingOtherChannel && backend.currentIsSmart
                                                                           && (index === backend.currentSmartTrackIndex)
                                    readonly property bool isCurrentOcme: root.inspectedIsOcme && index === 0
                                    readonly property bool activeRow: isCurrentSmart || isCurrentOcme
                                    Layout.fillWidth: true
                                    implicitHeight: 40
                                    radius: 9
                                    color: activeRow
                                           ? Qt.rgba(1, 1, 1, 0.08)
                                           : (lineRowMouse.containsMouse ? Qt.rgba(1, 1, 1, 0.05) : "transparent")
                                    border.width: activeRow ? 1 : 0
                                    border.color: Qt.rgba(1, 1, 1, 0.10)

                                    RowLayout {
                                        anchors.fill: parent
                                        anchors.leftMargin: 10
                                        anchors.rightMargin: 10
                                        spacing: 8

                                        Text {
                                            textFormat: Text.PlainText
                                            text: (index + 1 < 10 ? "0" : "") + (index + 1)
                                            font.family: Tokens.monoFamily
                                            font.pixelSize: 10
                                            font.weight: activeRow ? Font.Bold : Font.Normal
                                            color: activeRow ? theme.accentBright : theme.mutedText
                                        }

                                        ColumnLayout {
                                            Layout.fillWidth: true
                                            Layout.minimumWidth: 0
                                            spacing: 1

                                            Text {
                                                Layout.fillWidth: true
                                                textFormat: Text.PlainText
                                                text: modelData.title || ""
                                                font.family: Tokens.sansFamily
                                                font.pixelSize: 12
                                                font.weight: activeRow ? Font.DemiBold : Font.Normal
                                                color: activeRow ? theme.foreground : theme.secondaryText
                                                elide: Text.ElideRight
                                            }

                                            Text {
                                                visible: (modelData.creatorName || modelData.creator || "").length > 0
                                                Layout.fillWidth: true
                                                textFormat: Text.PlainText
                                                text: modelData.creatorName || modelData.creator || ""
                                                font.family: Tokens.sansFamily
                                                font.pixelSize: 10
                                                color: theme.mutedText
                                                elide: Text.ElideRight
                                            }
                                        }

                                        Text {
                                            textFormat: Text.PlainText
                                            text: activeRow && root.inspectedIsOcme
                                                  ? qsTr("LIVE")
                                                  : ((modelData.durationSeconds || modelData.durationSec || 0) > 0
                                                     ? root.fmtDuration(modelData.durationSeconds || modelData.durationSec)
                                                     : "")
                                            font.family: Tokens.monoFamily
                                            font.pixelSize: 10
                                            color: activeRow ? Tokens.liveGreen : theme.mutedText
                                        }
                                    }

                                    MouseArea {
                                        id: lineRowMouse
                                        anchors.fill: parent
                                        hoverEnabled: true
                                        cursorShape: (!root.peekingOtherChannel && backend.currentIsSmart) || (modelData.creatorCubiUrl || "").length > 0
                                                     ? Qt.PointingHandCursor : Qt.ArrowCursor
                                        onClicked: {
                                            if (!root.peekingOtherChannel && backend.currentIsSmart) {
                                                backend.playSmartChannelTrack(backend.currentChannelId, index, false)
                                            } else if (modelData.creatorCubiUrl && modelData.creatorCubiUrl.length > 0) {
                                                backend.openExternalEcosystemUrl(modelData.creatorCubiUrl)
                                            }
                                        }
                                    }
                                }
                            }

                            Text {
                                visible: root.inspectedIsOcme && root.activeProgramItems.length === 0
                                         && (root.peekingOtherChannel || !backend.currentIsSmart)
                                Layout.fillWidth: true
                                textFormat: Text.PlainText
                                text: qsTr("Continuous live broadcast — open Weekly TV Guide for upcoming shows.")
                                font.family: Tokens.sansFamily
                                font.pixelSize: 11
                                color: theme.mutedText
                                wrapMode: Text.Wrap
                            }
                        }

                        // Weekly TV Guide slots
                        ColumnLayout {
                            visible: root.explorerSubView === "guide"
                            Layout.fillWidth: true
                            spacing: 5

                            Repeater {
                                model: root.activeScheduleSlots.slice(0, 10)

                                Rectangle {
                                    required property var modelData
                                    readonly property bool isNow: modelData.position === "now"
                                    Layout.fillWidth: true
                                    implicitHeight: 42
                                    radius: 9
                                    color: isNow ? theme.accentSoft : Qt.rgba(1, 1, 1, 0.035)
                                    border.width: 1
                                    border.color: isNow ? theme.accentGlow : Qt.rgba(1, 1, 1, 0.06)

                                    RowLayout {
                                        anchors.fill: parent
                                        anchors.leftMargin: 10
                                        anchors.rightMargin: 10
                                        spacing: 8

                                        ColumnLayout {
                                            Layout.fillWidth: true
                                            Layout.minimumWidth: 0
                                            spacing: 1

                                            Text {
                                                Layout.fillWidth: true
                                                textFormat: Text.PlainText
                                                text: modelData.title || ""
                                                font.family: Tokens.sansFamily
                                                font.pixelSize: 12
                                                font.weight: isNow ? Font.DemiBold : Font.Medium
                                                color: theme.foreground
                                                elide: Text.ElideRight
                                            }

                                            Text {
                                                Layout.fillWidth: true
                                                textFormat: Text.PlainText
                                                text: ((modelData.dayName || "") + " · " + (modelData.timeRange || "")).trim()
                                                font.family: Tokens.monoFamily
                                                font.pixelSize: 10
                                                color: theme.mutedText
                                                elide: Text.ElideRight
                                            }
                                        }

                                        Text {
                                            textFormat: Text.PlainText
                                            text: isNow ? qsTr("ON AIR") : (modelData.position === "next" ? qsTr("NEXT") : "")
                                            font.family: Tokens.monoFamily
                                            font.pixelSize: 9
                                            font.weight: Font.Bold
                                            color: isNow ? Tokens.liveGreen : theme.accentBright
                                        }
                                    }
                                }
                            }

                            Text {
                                visible: (root.inspectedDetails.tvGuideUrl || "").length > 0
                                textFormat: Text.PlainText
                                text: qsTr("Open Full Web TV Guide ↗")
                                font.family: Tokens.sansFamily
                                font.pixelSize: 11
                                font.weight: Font.Medium
                                color: fullGuideMouse.containsMouse ? theme.foreground : theme.accentBright
                                Layout.topMargin: 4

                                MouseArea {
                                    id: fullGuideMouse
                                    anchors.fill: parent
                                    hoverEnabled: true
                                    cursorShape: Qt.PointingHandCursor
                                    onClicked: backend.openExternalEcosystemUrl(root.inspectedDetails.tvGuideUrl || "")
                                }
                            }
                        }
                    }

                    // 5. EXPLORE THE NETWORK (Zoom Out — Peek or Tune ANY OCME Channel)
                    ColumnLayout {
                        Layout.fillWidth: true
                        spacing: 6

                        RowLayout {
                            Layout.fillWidth: true
                            Text {
                                textFormat: Text.PlainText
                                text: qsTr("EXPLORE NETWORK · %1/%2 LIVE")
                                      .arg(backend.ocmeNetworkStats.liveChannels || 0)
                                      .arg(backend.ocmeNetworkStats.totalChannels || backend.ocmeChannels.length)
                                font.family: Tokens.monoFamily
                                font.pixelSize: 9
                                font.weight: Font.DemiBold
                                font.letterSpacing: 0.8
                                color: theme.mutedText
                            }
                            Item { Layout.fillWidth: true }
                            Text {
                                textFormat: Text.PlainText
                                text: qsTr("All Channels")
                                font.family: Tokens.sansFamily
                                font.pixelSize: 10
                                font.weight: Font.Medium
                                color: allChMouse.containsMouse ? theme.foreground : theme.accentBright

                                MouseArea {
                                    id: allChMouse
                                    anchors.fill: parent
                                    hoverEnabled: true
                                    cursorShape: Qt.PointingHandCursor
                                    onClicked: root.tabSelected("channels")
                                }
                            }
                        }

                        ColumnLayout {
                            Layout.fillWidth: true
                            spacing: 6

                            Repeater {
                                model: backend.ocmeChannels

                                Rectangle {
                                    required property var modelData
                                    readonly property bool isPlaying: modelData.id === backend.currentChannelId
                                    readonly property bool isInspected: modelData.id === root.effectiveChannelId
                                    readonly property bool isLiveCh: !!modelData.playable && modelData.channelMode !== "test"
                                    readonly property bool hasChAccent: root.hasValidHexAccent(modelData.accentColor)
                                    readonly property color chAccent: root.resolveAccentColor(modelData.accentColor, theme.accent)
                                    Layout.fillWidth: true
                                    implicitHeight: 54
                                    radius: 10
                                    color: isInspected
                                           ? Qt.rgba(1, 1, 1, 0.085)
                                           : (netMouse.containsMouse ? Qt.rgba(1, 1, 1, 0.055) : Qt.rgba(1, 1, 1, 0.03))
                                    border.width: 1
                                    border.color: isPlaying
                                                  ? chAccent
                                                  : (isInspected
                                                     ? (hasChAccent ? Qt.rgba(chAccent.r, chAccent.g, chAccent.b, 0.55) : theme.accentGlow)
                                                     : (hasChAccent ? Qt.rgba(chAccent.r, chAccent.g, chAccent.b, 0.24) : Qt.rgba(1, 1, 1, 0.07)))

                                    RowLayout {
                                        anchors.fill: parent
                                        anchors.leftMargin: 9
                                        anchors.rightMargin: 9
                                        spacing: 9

                                        // Mini channel thumbnail / badge
                                        Rectangle {
                                            implicitWidth: 38
                                            implicitHeight: 38
                                            radius: 7
                                            color: theme.surface1
                                            clip: true

                                            CrossfadeImage {
                                                anchors.fill: parent
                                                source: modelData.thumbnailUrl || modelData.posterUrl || ""
                                            }

                                            Text {
                                                anchors.centerIn: parent
                                                visible: !(modelData.thumbnailUrl || modelData.posterUrl)
                                                textFormat: Text.PlainText
                                                text: (modelData.displayNumber || "").replace("CH ", "")
                                                font.family: Tokens.monoFamily
                                                font.pixelSize: 11
                                                font.weight: Font.Bold
                                                color: isLiveCh ? theme.accentBright : theme.mutedText
                                            }
                                        }

                                        ColumnLayout {
                                            Layout.fillWidth: true
                                            Layout.minimumWidth: 0
                                            spacing: 1

                                            Text {
                                                Layout.fillWidth: true
                                                textFormat: Text.PlainText
                                                text: (modelData.displayNumber ? (modelData.displayNumber + " · ") : "")
                                                      + (modelData.shortName || modelData.title || "")
                                                font.family: Tokens.sansFamily
                                                font.pixelSize: 12
                                                font.weight: isPlaying || isInspected ? Font.DemiBold : Font.Medium
                                                color: isLiveCh ? theme.foreground : theme.mutedText
                                                elide: Text.ElideRight
                                            }

                                            Text {
                                                Layout.fillWidth: true
                                                textFormat: Text.PlainText
                                                text: (isLiveCh && modelData.liveShowTitle && modelData.liveShowTitle.length > 0)
                                                      ? modelData.liveShowTitle
                                                      : (modelData.domain || modelData.tagline || "")
                                                font.family: Tokens.sansFamily
                                                font.pixelSize: 10
                                                color: theme.mutedText
                                                elide: Text.ElideRight
                                            }
                                        }

                                        // Status badge OR direct Play button on hover
                                        Rectangle {
                                            implicitHeight: 22
                                            implicitWidth: chStatLbl.implicitWidth + 12
                                            radius: 6
                                            color: isPlaying
                                                   ? Qt.rgba(16/255, 185/255, 129/255, 0.20)
                                                   : (isLiveCh && playChipMouse.containsMouse ? theme.accent : Qt.rgba(1, 1, 1, 0.06))
                                            border.width: 1
                                            border.color: isPlaying
                                                          ? Qt.rgba(16/255, 185/255, 129/255, 0.42)
                                                          : (hasChAccent ? Qt.rgba(chAccent.r, chAccent.g, chAccent.b, 0.34) : "transparent")

                                            Text {
                                                id: chStatLbl
                                                anchors.centerIn: parent
                                                textFormat: Text.PlainText
                                                text: isPlaying
                                                      ? qsTr("ON AIR")
                                                      : (isLiveCh ? (netMouse.containsMouse ? qsTr("WATCH") : qsTr("LIVE")) : qsTr("STANDBY"))
                                                font.family: Tokens.monoFamily
                                                font.pixelSize: 9
                                                font.weight: Font.Bold
                                                color: isPlaying
                                                       ? Tokens.liveGreen
                                                       : (isLiveCh && playChipMouse.containsMouse ? theme.accentForeground : (isLiveCh ? theme.secondaryText : theme.mutedText))
                                            }

                                            MouseArea {
                                                id: playChipMouse
                                                anchors.fill: parent
                                                hoverEnabled: true
                                                cursorShape: isLiveCh ? Qt.PointingHandCursor : Qt.ArrowCursor
                                                onClicked: {
                                                    if (isLiveCh) {
                                                        backend.tuneChannelById(modelData.id)
                                                        root.resetPeekToPlaying()
                                                    }
                                                }
                                            }
                                        }
                                    }

                                    // Clicking card inspects its Showrunner / Creators / TV Guide without interrupting playback!
                                    // Double-clicking tunes immediately.
                                    MouseArea {
                                        id: netMouse
                                        anchors.fill: parent
                                        anchors.rightMargin: 64
                                        hoverEnabled: true
                                        cursorShape: Qt.PointingHandCursor
                                        onClicked: root.inspectChannel(modelData.id)
                                        onDoubleClicked: {
                                            if (isLiveCh) {
                                                backend.tuneChannelById(modelData.id)
                                                root.resetPeekToPlaying()
                                            }
                                        }
                                    }
                                }
                            }
                        }
                    }
                }
            }

            // =============================================================
            // TAB 2: CHANNELS (OCME Network | My Playlists | Community Hub)
            // =============================================================
            ColumnLayout {
                id: channelPane
                // Count badges move to tooltips in narrow docks. Keep both strips on one line
                // so the tabs never steal a second row from the Vault viewport.
                readonly property bool compact: drawerCard.width < 320
                visible: root.activeTab === "channels"
                Layout.fillWidth: true
                Layout.fillHeight: true
                spacing: root.vaultSpace(8, 2)

                // Sub-tabs row + actions
                RowLayout {
                    Layout.fillWidth: true
                    Layout.leftMargin: 12
                    Layout.rightMargin: 12
                    Layout.topMargin: root.vaultSpace(10, 2)
                    spacing: channelPane.compact ? 3 : 6

                    Repeater {
                        model: [
                            { id: "ocme",      shortLabel: qsTr("OCME"), label: qsTr("OCME (%1)").arg(backend.ocmeChannels.length) },
                            { id: "vault",     shortLabel: qsTr("Vault"), label: qsTr("Vault (%1)").arg(vault.notUploadedCount) },
                            { id: "playlists", label: qsTr("Playlists") },
                            { id: "community", label: qsTr("Hub") }
                        ]

                        Rectangle {
                            required property var modelData
                            objectName: "channelTab-" + modelData.id
                            readonly property bool sel: root.channelsSubTab === modelData.id
                            implicitHeight: 26
                            Layout.fillWidth: true
                            Layout.minimumWidth: 24
                            implicitWidth: cSubLbl.implicitWidth + (channelPane.compact ? 6 : 16)
                            Accessible.name: modelData.label
                            ToolTip.visible: tabMouse.containsMouse && (channelPane.compact || cSubLbl.truncated)
                            ToolTip.text: modelData.label
                            ToolTip.delay: 400
                            radius: 8
                            color: sel ? theme.accentSoft : Qt.rgba(1, 1, 1, 0.04)
                            border.width: 1
                            border.color: sel ? theme.accent : Qt.rgba(1, 1, 1, 0.08)

                            Text {
                                id: cSubLbl
                                anchors.centerIn: parent
                                width: Math.max(0, parent.width - 4)
                                horizontalAlignment: Text.AlignHCenter
                                elide: Text.ElideRight
                                textFormat: Text.PlainText
                                text: channelPane.compact && modelData.shortLabel ? modelData.shortLabel : modelData.label
                                font.family: Tokens.sansFamily
                                font.pixelSize: 11
                                font.weight: sel ? Font.DemiBold : Font.Medium
                                color: sel ? theme.accentBright : theme.secondaryText
                            }

                            MouseArea {
                                id: tabMouse
                                hoverEnabled: true
                                anchors.fill: parent
                                cursorShape: Qt.PointingHandCursor
                                onClicked: {
                                    root.channelsSubTab = modelData.id
                                    if (modelData.id === "community" && backend.communityPlaylists.length === 0)
                                        backend.refreshCommunityPlaylists("", "", "", false, "trending")
                                }
                            }
                        }
                    }

                    IconButton {
                        objectName: "channelDirectoryRefresh"
                        visible: root.channelsSubTab === "ocme"
                        iconName: "refresh"
                        iconSize: 13
                        buttonSize: 26
                        circular: true
                        tooltip: qsTr("Refresh OCME Directory")
                        onClicked: backend.refreshOcmeDirectory(true)
                    }

                    IconButton {
                        visible: root.channelsSubTab === "vault"
                        iconName: "refresh"
                        iconSize: 13
                        buttonSize: 26
                        circular: true
                        tooltip: qsTr("Rescan All Project Videos")
                        onClicked: vault.rescanProjects()
                    }

                    IconButton {
                        visible: root.channelsSubTab === "playlists"
                        iconName: "plus"
                        iconSize: 13
                        buttonSize: 26
                        circular: true
                        tooltip: qsTr("New Playlist")
                        onClicked: {
                            const id = backend.createPlaylist(qsTr("New Playlist"))
                            if (id.length > 0)
                                root.openPlaylistEditorRequested(id)
                        }
                    }
                }

                // 2a. OCME Network Channels List
                ListView {
                    objectName: "channelDirectoryList"
                    visible: root.channelsSubTab === "ocme"
                    Layout.fillWidth: true
                    Layout.fillHeight: true
                    Layout.leftMargin: 12
                    Layout.rightMargin: 12
                    Layout.bottomMargin: 12
                    spacing: 7
                    clip: true
                    model: backend.ocmeChannels
                    ScrollBar.vertical: ScrollBar { policy: ScrollBar.AsNeeded; width: 4 }

                    delegate: Rectangle {
                        required property var modelData
                        readonly property bool isCurrent: modelData.id === backend.currentChannelId
                        readonly property bool isLiveCh: !!modelData.playable && modelData.channelMode !== "test"
                        readonly property bool hasChAccent: root.hasValidHexAccent(modelData.accentColor)
                        readonly property color chAccent: root.resolveAccentColor(modelData.accentColor, theme.accent)
                        width: ListView.view.width
                        implicitHeight: 68
                        radius: 11
                        color: isCurrent
                               ? theme.accentSoft
                               : (ocMouse.containsMouse ? Qt.rgba(1, 1, 1, 0.07) : Qt.rgba(1, 1, 1, 0.035))
                        border.width: 1
                        border.color: isCurrent
                                      ? chAccent
                                      : (hasChAccent ? Qt.rgba(chAccent.r, chAccent.g, chAccent.b, 0.24) : Qt.rgba(1, 1, 1, 0.08))

                        RowLayout {
                            anchors.fill: parent
                            anchors.margins: 10
                            spacing: 10

                            Rectangle {
                                implicitWidth: 52
                                implicitHeight: 46
                                radius: 8
                                color: theme.surface1
                                clip: true

                                CrossfadeImage {
                                    anchors.fill: parent
                                    source: modelData.thumbnailUrl || modelData.posterUrl || ""
                                }

                                Rectangle {
                                    anchors.left: parent.left
                                    anchors.top: parent.top
                                    anchors.margins: 4
                                    implicitHeight: 15
                                    implicitWidth: numTxt.implicitWidth + 8
                                    radius: 4
                                    color: isCurrent ? theme.accent : "#cc06050b"
                                    border.width: 1
                                    border.color: hasChAccent
                                                  ? Qt.rgba(chAccent.r, chAccent.g, chAccent.b, isCurrent ? 0.85 : 0.48)
                                                  : (isCurrent ? theme.accent : Qt.rgba(1, 1, 1, 0.12))

                                    Text {
                                        id: numTxt
                                        anchors.centerIn: parent
                                        textFormat: Text.PlainText
                                        text: (modelData.displayNumber || "").replace("CH ", "")
                                        font.family: Tokens.monoFamily
                                        font.pixelSize: 9
                                        font.weight: Font.Bold
                                        color: isCurrent ? theme.accentForeground : theme.foreground
                                    }
                                }
                            }

                            ColumnLayout {
                                Layout.fillWidth: true
                                Layout.minimumWidth: 0
                                spacing: 2

                                RowLayout {
                                    Layout.fillWidth: true
                                    spacing: 6

                                    Text {
                                        Layout.fillWidth: true
                                        textFormat: Text.PlainText
                                        text: modelData.title || ""
                                        font.family: Tokens.sansFamily
                                        font.pixelSize: 12
                                        font.weight: Font.DemiBold
                                        color: isLiveCh ? theme.foreground : theme.mutedText
                                        elide: Text.ElideRight
                                    }

                                    Text {
                                        textFormat: Text.PlainText
                                        text: isLiveCh ? qsTr("LIVE") : qsTr("STANDBY")
                                        font.family: Tokens.monoFamily
                                        font.pixelSize: 9
                                        font.weight: Font.Bold
                                        color: isLiveCh ? Tokens.liveGreen : theme.mutedText
                                    }
                                }

                                Text {
                                    Layout.fillWidth: true
                                    textFormat: Text.PlainText
                                    text: (isLiveCh && modelData.liveShowTitle && modelData.liveShowTitle.length > 0)
                                          ? modelData.liveShowTitle
                                          : (modelData.tagline || "")
                                    font.family: Tokens.sansFamily
                                    font.pixelSize: 11
                                    color: theme.secondaryText
                                    elide: Text.ElideRight
                                }

                                Text {
                                    Layout.fillWidth: true
                                    textFormat: Text.PlainText
                                    text: modelData.domain || ""
                                    font.family: Tokens.monoFamily
                                    font.pixelSize: 10
                                    color: theme.mutedText
                                    elide: Text.ElideRight
                                }
                            }
                        }

                        MouseArea {
                            id: ocMouse
                            anchors.fill: parent
                            hoverEnabled: true
                            cursorShape: isLiveCh ? Qt.PointingHandCursor : Qt.ArrowCursor
                            onClicked: {
                                if (isLiveCh) {
                                    backend.tuneChannelById(modelData.id)
                                    root.resetPeekToPlaying()
                                } else {
                                    root.inspectChannel(modelData.id)
                                    root.tabSelected("explorer")
                                }
                            }
                        }
                    }
                }

                // 2a-bis. Consolidated Local Video Vault & OCME Upload Tracker
                ColumnLayout {
                    visible: root.channelsSubTab === "vault"
                    Layout.fillWidth: true
                    Layout.fillHeight: true
                    Layout.leftMargin: 12
                    Layout.rightMargin: 12
                    Layout.bottomMargin: root.vaultSpace(12, 2)
                    spacing: root.vaultSpace(8, 2)

                    // Filter chips: All | Pending OCME | On OCME
                    RowLayout {
                        Layout.fillWidth: true
                        spacing: channelPane.compact ? 3 : 5

                        Repeater {
                            model: [
                                { id: "all",          shortLabel: qsTr("All"), label: qsTr("All (%1)").arg(vault.totalCount) },
                                { id: "not_uploaded", shortLabel: qsTr("Pending"), label: qsTr("Pending (%1)").arg(vault.notUploadedCount) },
                                { id: "uploaded",     shortLabel: qsTr("On OCME"), label: qsTr("On OCME (%1)").arg(vault.uploadedCount) }
                            ]

                            Rectangle {
                                required property var modelData
                                readonly property bool sel: vault.filterMode === modelData.id
                                implicitHeight: 24
                                Layout.fillWidth: channelPane.compact
                                Layout.minimumWidth: 24
                                implicitWidth: vfLbl.implicitWidth + (channelPane.compact ? 6 : 14)
                                Accessible.name: modelData.label
                                ToolTip.visible: filterMouse.containsMouse && (channelPane.compact || vfLbl.truncated)
                                ToolTip.text: modelData.label
                                ToolTip.delay: 400
                                radius: 7
                                color: sel
                                       ? (modelData.id === "uploaded" ? Qt.rgba(0.06, 0.72, 0.51, 0.24)
                                          : (modelData.id === "not_uploaded" ? Qt.rgba(0.96, 0.62, 0.04, 0.22) : theme.accentSoft))
                                       : Qt.rgba(1, 1, 1, 0.04)
                                border.width: 1
                                border.color: sel
                                              ? (modelData.id === "uploaded" ? "#10b981"
                                                 : (modelData.id === "not_uploaded" ? "#f59e0b" : theme.accent))
                                              : Qt.rgba(1, 1, 1, 0.08)

                                Text {
                                    id: vfLbl
                                    anchors.centerIn: parent
                                    width: Math.max(0, parent.width - 4)
                                    horizontalAlignment: Text.AlignHCenter
                                    elide: Text.ElideRight
                                    textFormat: Text.PlainText
                                    text: channelPane.compact ? modelData.shortLabel : modelData.label
                                    font.family: Tokens.monoFamily
                                    font.pixelSize: 10
                                    font.weight: sel ? Font.Bold : Font.Medium
                                    color: sel ? theme.foreground : theme.secondaryText
                                }

                                MouseArea {
                                    id: filterMouse
                                    hoverEnabled: true
                                    anchors.fill: parent
                                    cursorShape: Qt.PointingHandCursor
                                    onClicked: vault.filterMode = modelData.id
                                }
                            }
                        }

                        Item { visible: !channelPane.compact; Layout.fillWidth: true }

                        Rectangle {
                            id: linkedToggle
                            objectName: "channelLinkedToggle"
                            visible: root.linkedPlaylistsRef !== null
                            enabled: root.open && visible
                            implicitHeight: 24
                            readonly property string fullLabel: qsTr("Linked (%1)").arg(root.linkedPlaylistsRef ? root.linkedPlaylistsRef.count : 0)
                            Layout.fillWidth: channelPane.compact
                            Layout.minimumWidth: 24
                            implicitWidth: lpToggleLbl.implicitWidth + (channelPane.compact ? 6 : 14)
                            Accessible.name: fullLabel
                            Accessible.role: Accessible.CheckBox
                            Accessible.checked: root.showLinkedPlaylists
                            Accessible.onPressAction: toggle()
                            activeFocusOnTab: true
                            function toggle() { root.showLinkedPlaylists = !root.showLinkedPlaylists }
                            // Claim these keys before the shell can tune a channel or start playback.
                            function activationKey(event) {
                                return (event.modifiers === Qt.NoModifier || event.modifiers === Qt.KeypadModifier)
                                       && (event.key === Qt.Key_Space || event.key === Qt.Key_Return || event.key === Qt.Key_Enter)
                            }
                            Keys.onShortcutOverride: function(event) {
                                if (activationKey(event)) event.accepted = true
                            }
                            Keys.onPressed: function(event) {
                                if (!activationKey(event)) return
                                event.accepted = true
                                if (!event.isAutoRepeat) toggle()
                            }
                            ToolTip.visible: linkedMouse.containsMouse && (channelPane.compact || lpToggleLbl.truncated)
                            ToolTip.text: fullLabel
                            ToolTip.delay: 400
                            radius: 7
                            color: root.showLinkedPlaylists ? Qt.rgba(0.22, 0.91, 1.0, 0.20) : Qt.rgba(1, 1, 1, 0.04)
                            border.width: activeFocus ? 2 : 1
                            border.color: activeFocus ? theme.accent : root.showLinkedPlaylists ? "#38e8ff" : Qt.rgba(1, 1, 1, 0.08)

                            Text {
                                id: lpToggleLbl
                                anchors.centerIn: parent
                                width: Math.max(0, parent.width - 4)
                                horizontalAlignment: Text.AlignHCenter
                                elide: Text.ElideRight
                                textFormat: Text.PlainText
                                text: channelPane.compact ? qsTr("Linked") : parent.fullLabel
                                font.family: Tokens.monoFamily
                                font.pixelSize: 10
                                font.weight: root.showLinkedPlaylists ? Font.Bold : Font.Medium
                                color: root.showLinkedPlaylists ? "#38e8ff" : theme.secondaryText
                            }

                            MouseArea {
                                id: linkedMouse
                                hoverEnabled: true
                                anchors.fill: parent
                                cursorShape: Qt.PointingHandCursor
                                onClicked: linkedToggle.toggle()
                            }
                        }
                    }

                    SearchField {
                        id: vaultSearchField
                        Layout.preferredHeight: root.vaultSpace(implicitHeight, 28)
                        visible: !root.showLinkedPlaylists
                        Layout.fillWidth: true
                        iconName: "search"
                        placeholderText: qsTr("Filter local videos or projects...")
                        onTextChanged: vault.searchQuery = text
                    }

                    // Linked Playlists Panel (One-Way & E2EE Shared Archives)
                    ListView {
                        id: linkedList
                        objectName: "channelLinkedList"
                        visible: root.showLinkedPlaylists
                        Layout.fillWidth: true
                        Layout.fillHeight: true
                        spacing: 7
                        snapMode: height < 2 * root.linkedRowHeight ? ListView.SnapToItem : ListView.NoSnap
                        clip: true
                        model: root.linkedPlaylistsRef ? root.linkedPlaylistsRef.playlists : []
                        ScrollBar.vertical: ScrollBar { policy: ScrollBar.AsNeeded; width: 4 }

                        delegate: Rectangle {
                            required property var modelData
                            objectName: "linkedPlaylistRow"
                            width: ListView.view.width
                            implicitHeight: Math.max(root.minimumLinkedRowHeight, lpCol.implicitHeight + 16)
                            radius: 11
                            color: Qt.rgba(1, 1, 1, 0.04)
                            border.width: 1
                            border.color: modelData.syncMode === "single_owner"
                                          ? Qt.rgba(0.22, 0.91, 1.0, 0.35)
                                          : Qt.rgba(1, 1, 1, 0.12)

                            ColumnLayout {
                                id: lpCol
                                anchors.fill: parent
                                anchors.margins: 8
                                spacing: 5

                                RowLayout {
                                    Layout.fillWidth: true
                                    spacing: 6

                                    Text {
                                        Layout.fillWidth: true
                                        textFormat: Text.PlainText
                                        text: modelData.title
                                        font.family: Tokens.sansFamily
                                        font.pixelSize: 12
                                        font.weight: Font.DemiBold
                                        color: theme.foreground
                                        elide: Text.ElideRight
                                    }

                                    Rectangle {
                                        implicitHeight: 18
                                        implicitWidth: lpModeLbl.implicitWidth + 10
                                        radius: 5
                                        color: Qt.rgba(0.22, 0.91, 1.0, 0.14)
                                        Text {
                                            id: lpModeLbl
                                            anchors.centerIn: parent
                                            textFormat: Text.PlainText
                                            text: modelData.syncMode === "single_owner" ? qsTr("One-Way") : qsTr("Shared")
                                            font.family: Tokens.monoFamily
                                            font.pixelSize: 9
                                            color: "#38e8ff"
                                        }
                                    }
                                }

                                Text {
                                    Layout.fillWidth: true
                                    textFormat: Text.PlainText
                                    text: qsTr("%1/%2 local · rev %3 · epoch %4")
                                              .arg(modelData.localItems)
                                              .arg(modelData.totalItems)
                                              .arg(modelData.revision)
                                              .arg(modelData.epoch)
                                    font.family: Tokens.monoFamily
                                    font.pixelSize: 10
                                    color: theme.secondaryText
                                }

                                RowLayout {
                                    Layout.fillWidth: true
                                    spacing: 6

                                    Rectangle {
                                        implicitHeight: 22
                                        implicitWidth: dlAllLbl.implicitWidth + 12
                                        radius: 6
                                        color: Qt.rgba(0.22, 0.91, 1.0, 0.16)
                                        border.width: 1
                                        border.color: Qt.rgba(0.22, 0.91, 1.0, 0.40)

                                        Text {
                                            id: dlAllLbl
                                            anchors.centerIn: parent
                                            textFormat: Text.PlainText
                                            text: qsTr("Download All")
                                            font.family: Tokens.sansFamily
                                            font.pixelSize: 10
                                            color: "#38e8ff"
                                        }

                                        MouseArea {
                                            anchors.fill: parent
                                            cursorShape: Qt.PointingHandCursor
                                            onClicked: root.linkedPlaylistsRef.downloadAll(modelData.playlistId)
                                        }
                                    }

                                    Rectangle {
                                        implicitHeight: 22
                                        implicitWidth: fcLbl.implicitWidth + 12
                                        radius: 6
                                        color: Qt.rgba(1, 1, 1, 0.06)
                                        border.width: 1
                                        border.color: Qt.rgba(1, 1, 1, 0.14)

                                        Text {
                                            id: fcLbl
                                            anchors.centerIn: parent
                                            textFormat: Text.PlainText
                                            text: qsTr("Free Cache")
                                            font.family: Tokens.sansFamily
                                            font.pixelSize: 10
                                            color: theme.secondaryText
                                        }

                                        MouseArea {
                                            anchors.fill: parent
                                            cursorShape: Qt.PointingHandCursor
                                            onClicked: root.linkedPlaylistsRef.freeLocalSpace(modelData.playlistId)
                                        }
                                    }
                                }
                            }
                        }
                    }

                    ListView {
                        objectName: "channelVaultList"
                        visible: !root.showLinkedPlaylists
                        Layout.fillWidth: true
                        Layout.fillHeight: true
                        spacing: 7
                        snapMode: height >= 44 && height < 96 ? ListView.SnapToItem : ListView.NoSnap
                        clip: true
                        model: vault.videos
                        ScrollBar.vertical: ScrollBar { policy: ScrollBar.AsNeeded; width: 4 }

                        delegate: Rectangle {
                            required property var modelData
                            id: vaultRow
                            objectName: "vaultVideoRow"
                            readonly property bool shortRow: ListView.view.height < 96
                            readonly property bool narrow: width < 296
                            readonly property bool isPlayingThis: vault.activeVaultPath === modelData.vaultPath
                            readonly property bool isUploaded: !!modelData.isUploaded
                            readonly property bool isSelectedForShare: vault.selectedPaths.indexOf(modelData.vaultPath) >= 0
                            width: ListView.view.width
                            implicitHeight: shortRow ? 44 : 96
                            radius: 11
                            color: isPlayingThis
                                   ? theme.accentSoft
                                   : (vMouse.containsMouse ? Qt.rgba(1, 1, 1, 0.075) : Qt.rgba(1, 1, 1, 0.035))
                            border.width: 1
                            border.color: isPlayingThis
                                          ? theme.accent
                                          : (isUploaded ? Qt.rgba(0.06, 0.72, 0.51, 0.35) : Qt.rgba(0.96, 0.62, 0.04, 0.28))

                            MouseArea {
                                id: vMouse
                                anchors.fill: parent
                                hoverEnabled: true
                                cursorShape: Qt.PointingHandCursor
                                onClicked: vault.playVideo(modelData.vaultPath)
                            }

                            ColumnLayout {
                                anchors.fill: parent
                                anchors.margins: vaultRow.shortRow ? 3 : 8
                                spacing: vaultRow.shortRow ? 1 : 6

                                RowLayout {
                                    Layout.fillWidth: true
                                    spacing: 9

                                    // 16:9 poster thumbnail + duration pill
                                    Rectangle {
                                        visible: !vaultRow.shortRow
                                        implicitWidth: 84
                                        implicitHeight: 48
                                        radius: 7
                                        color: theme.surface1
                                        clip: true

                                        CrossfadeImage {
                                            anchors.fill: parent
                                            source: modelData.thumbnailUrl || ""
                                        }

                                        Rectangle {
                                            anchors.right: parent.right
                                            anchors.bottom: parent.bottom
                                            anchors.margins: 3
                                            implicitHeight: 14
                                            implicitWidth: durTxt.implicitWidth + 6
                                            radius: 4
                                            color: "#cc06050b"

                                            Text {
                                                id: durTxt
                                                anchors.centerIn: parent
                                                textFormat: Text.PlainText
                                                text: modelData.durationLabel || ""
                                                font.family: Tokens.monoFamily
                                                font.pixelSize: 9
                                                font.weight: Font.Bold
                                                color: "#f8fafc"
                                            }
                                        }
                                    }

                                    ColumnLayout {
                                        Layout.fillWidth: true
                                        Layout.minimumWidth: 0
                                        spacing: 2

                                        Text {
                                            Layout.fillWidth: true
                                            textFormat: Text.PlainText
                                            text: modelData.title || ""
                                            font.family: Tokens.sansFamily
                                            font.pixelSize: vaultRow.shortRow ? 11 : 12
                                            ToolTip {
                                                visible: vaultRow.shortRow && vMouse.containsMouse && vaultDetails.text.length > 0
                                                width: vaultRow.width
                                                delay: 500
                                                contentItem: Text {
                                                    textFormat: Text.PlainText
                                                    text: vaultDetails.text
                                                    color: theme.foreground
                                                    elide: Text.ElideRight
                                                }
                                            }
                                            font.weight: Font.DemiBold
                                            color: theme.foreground
                                            elide: Text.ElideRight
                                        }

                                        Text {
                                            id: vaultDetails
                                            Layout.fillWidth: true
                                            textFormat: Text.PlainText
                                            visible: !vaultRow.shortRow
                                            text: (modelData.project || "") + (modelData.resolutionLabel ? (" · " + modelData.resolutionLabel) : "") + (modelData.sizeLabel ? (" · " + modelData.sizeLabel) : "")
                                            font.family: Tokens.monoFamily
                                            font.pixelSize: 10
                                            color: theme.mutedText
                                            elide: Text.ElideRight
                                        }
                                    }
                                }

                                // Bottom status & 1-click actions row
                                RowLayout {
                                    Layout.fillWidth: true
                                    spacing: vaultRow.narrow ? 3 : 6

                                    Rectangle {
                                        Layout.fillWidth: vaultRow.narrow
                                        Layout.minimumWidth: 24
                                        implicitHeight: 20
                                        implicitWidth: stLbl.implicitWidth + 10
                                        radius: 5
                                        color: isUploaded ? Qt.rgba(0.06, 0.72, 0.51, 0.22) : Qt.rgba(0.96, 0.62, 0.04, 0.20)
                                        border.width: 1
                                        border.color: isUploaded ? "#10b981" : "#f59e0b"

                                        Text {
                                            id: stLbl
                                            anchors.centerIn: parent
                                            width: Math.max(0, parent.width - 4)
                                            horizontalAlignment: Text.AlignHCenter
                                            elide: Text.ElideRight
                                            textFormat: Text.PlainText
                                            text: isUploaded ? qsTr("ON OCME ✓") : qsTr("NOT ON OCME")
                                            font.family: Tokens.monoFamily
                                            font.pixelSize: 9
                                            font.weight: Font.Bold
                                            color: isUploaded ? "#34d399" : "#fbbf24"
                                        }
                                    }

                                    Item { visible: !vaultRow.narrow; Layout.fillWidth: true }

                                    Rectangle {
                                        implicitHeight: 22
                                        implicitWidth: playBtnLbl.implicitWidth + (vaultRow.narrow ? 8 : 14)
                                        radius: 6
                                        color: theme.accentSoft
                                        border.width: 1
                                        border.color: theme.accent

                                        Text {
                                            id: playBtnLbl
                                            anchors.centerIn: parent
                                            textFormat: Text.PlainText
                                            text: isPlayingThis ? qsTr("Playing") : qsTr("Play")
                                            font.family: Tokens.sansFamily
                                            font.pixelSize: 10
                                            font.weight: Font.DemiBold
                                            color: theme.accentBright
                                        }

                                        MouseArea {
                                            anchors.fill: parent
                                            cursorShape: Qt.PointingHandCursor
                                            onClicked: vault.playVideo(modelData.vaultPath)
                                        }
                                    }

                                    Rectangle {
                                        visible: !isUploaded
                                        implicitHeight: 22
                                        implicitWidth: upBtnLbl.implicitWidth + (vaultRow.narrow ? 8 : 14)
                                        radius: 6
                                        color: Qt.rgba(0.22, 0.91, 1.0, 0.14)
                                        border.width: 1
                                        border.color: "#38e8ff"

                                        Text {
                                            id: upBtnLbl
                                            anchors.centerIn: parent
                                            textFormat: Text.PlainText
                                            text: qsTr("Upload")
                                            font.family: Tokens.sansFamily
                                            font.pixelSize: 10
                                            font.weight: Font.DemiBold
                                            color: "#38e8ff"
                                        }

                                        MouseArea {
                                            anchors.fill: parent
                                            cursorShape: Qt.PointingHandCursor
                                            onClicked: root.openUploadVaultVideoRequested(modelData.vaultPath)
                                        }
                                    }

                                    Rectangle {
                                        implicitHeight: 22
                                        implicitWidth: Math.max(22, selLbl.implicitWidth + 10)
                                        radius: 6
                                        color: isSelectedForShare ? Qt.rgba(0.55, 0.36, 0.96, 0.28) : Qt.rgba(1, 1, 1, 0.06)
                                        border.width: 1
                                        border.color: isSelectedForShare ? "#a78bfa" : Qt.rgba(1, 1, 1, 0.14)

                                        Text {
                                            id: selLbl
                                            anchors.centerIn: parent
                                            textFormat: Text.PlainText
                                            text: isSelectedForShare ? "☑" : "☐"
                                            font.family: Tokens.monoFamily
                                            font.pixelSize: 11
                                            font.weight: Font.Bold
                                            color: isSelectedForShare ? "#ddd6fe" : theme.secondaryText
                                        }

                                        MouseArea {
                                            anchors.fill: parent
                                            cursorShape: Qt.PointingHandCursor
                                            onClicked: vault.toggleSelect(modelData.vaultPath)
                                        }
                                    }

                                    Rectangle {
                                        implicitHeight: 22
                                        objectName: "vaultOcmeToggle"
                                        implicitWidth: Math.max(22, togLbl.implicitWidth + 10)
                                        radius: 6
                                        color: Qt.rgba(1, 1, 1, 0.06)
                                        border.width: 1
                                        border.color: Qt.rgba(1, 1, 1, 0.14)

                                        Text {
                                            id: togLbl
                                            anchors.centerIn: parent
                                            textFormat: Text.PlainText
                                            text: isUploaded ? "↺" : "✓"
                                            font.family: Tokens.monoFamily
                                            font.pixelSize: 11
                                            font.weight: Font.Bold
                                            color: theme.secondaryText
                                        }

                                        MouseArea {
                                            anchors.fill: parent
                                            cursorShape: Qt.PointingHandCursor
                                            onClicked: vault.toggleOcmeStatus(modelData.sha256)
                                        }
                                    }
                                }
                            }
                        }
                    }

                    // Compact E2EE Share Vault Action Bar (Creator Cubi + Thread Mesh)
                    Rectangle {
                        Layout.fillWidth: true
                        readonly property int verticalPadding: root.vaultSpace(7, 2)
                        implicitHeight: shareVaultCol.implicitHeight + 2 * verticalPadding
                        radius: 10
                        color: Qt.rgba(0.55, 0.36, 0.96, 0.10)
                        border.width: 1
                        border.color: Qt.rgba(0.65, 0.54, 0.98, 0.32)

                        ColumnLayout {
                            id: shareVaultCol
                            anchors.fill: parent
                            anchors.margins: 7
                            anchors.topMargin: parent.verticalPadding
                            anchors.bottomMargin: parent.verticalPadding
                            spacing: 5

                            RowLayout {
                                Layout.fillWidth: true
                                spacing: 6

                                Rectangle {
                                    Layout.fillWidth: true
                                    implicitHeight: 26
                                    radius: 7
                                    color: (vault.selectedCount > 0 && !vault.shareVaultBusy)
                                           ? Qt.rgba(0.55, 0.36, 0.96, 0.34)
                                           : Qt.rgba(1, 1, 1, 0.05)
                                    border.width: 1
                                    border.color: (vault.selectedCount > 0 && !vault.shareVaultBusy)
                                                  ? "#a78bfa"
                                                  : Qt.rgba(1, 1, 1, 0.12)

                                    Text {
                                        anchors.centerIn: parent
                                        textFormat: Text.PlainText
                                        text: vault.selectedCount > 0
                                              ? qsTr("Send %1 to Cubi Vault (E2EE)").arg(vault.selectedCount)
                                              : qsTr("Select items to Share Vault")
                                        font.family: Tokens.sansFamily
                                        font.pixelSize: 10
                                        font.weight: Font.DemiBold
                                        color: vault.selectedCount > 0 ? "#ede9fe" : theme.secondaryText
                                    }

                                    MouseArea {
                                        anchors.fill: parent
                                        enabled: vault.selectedCount > 0 && !vault.shareVaultBusy
                                        cursorShape: enabled ? Qt.PointingHandCursor : Qt.ArrowCursor
                                        onClicked: vault.shareSelectedToCubi("", "", "")
                                    }
                                }

                                Rectangle {
                                    implicitHeight: 26
                                    implicitWidth: pullLbl.implicitWidth + 14
                                    radius: 7
                                    color: Qt.rgba(0.22, 0.91, 1.0, 0.14)
                                    border.width: 1
                                    border.color: Qt.rgba(0.22, 0.91, 1.0, 0.38)

                                    Text {
                                        id: pullLbl
                                        anchors.centerIn: parent
                                        textFormat: Text.PlainText
                                        text: qsTr("Pull")
                                        font.family: Tokens.sansFamily
                                        font.pixelSize: 10
                                        font.weight: Font.DemiBold
                                        color: "#38e8ff"
                                    }

                                    MouseArea {
                                        anchors.fill: parent
                                        enabled: !vault.shareVaultBusy
                                        cursorShape: enabled ? Qt.PointingHandCursor : Qt.ArrowCursor
                                        onClicked: vault.pullFromCubi("", "")
                                    }
                                }

                                Rectangle {
                                    visible: vault.selectedCount > 0
                                    implicitHeight: 26
                                    implicitWidth: clrLbl.implicitWidth + 12
                                    radius: 7
                                    color: Qt.rgba(1, 1, 1, 0.06)
                                    border.width: 1
                                    border.color: Qt.rgba(1, 1, 1, 0.14)

                                    Text {
                                        id: clrLbl
                                        anchors.centerIn: parent
                                        textFormat: Text.PlainText
                                        text: qsTr("Clear")
                                        font.family: Tokens.sansFamily
                                        font.pixelSize: 10
                                        color: theme.secondaryText
                                    }

                                    MouseArea {
                                        anchors.fill: parent
                                        cursorShape: Qt.PointingHandCursor
                                        onClicked: vault.clearSelection()
                                    }
                                }
                            }

                            Text {
                                id: vaultStatus
                                visible: vault.shareVaultStatus.length > 0 || vault.shareVaultError.length > 0
                                Layout.fillWidth: true
                                textFormat: Text.PlainText
                                text: vault.shareVaultError.length > 0 ? vault.shareVaultError : vault.shareVaultStatus
                                font.family: Tokens.monoFamily
                                font.pixelSize: 9
                                color: vault.shareVaultError.length > 0 ? "#fbbf24" : "#c4b5fd"
                                elide: Text.ElideRight
                                objectName: "vaultTransferStatus"
                                activeFocusOnTab: truncated
                                Accessible.name: text
                                HoverHandler { id: statusHover }
                                ToolTip {
                                    id: statusTip
                                    // Read-only detail must not intercept scroll input.
                                    enabled: false
                                    objectName: "vaultTransferDetail"
                                    visible: vaultStatus.visible && vaultStatus.truncated
                                             && (statusHover.hovered || vaultStatus.activeFocus)
                                             && (!root.panelScrolls || vaultStatus.mapToItem(root, 0, vaultStatus.height).y
                                                                      <= root.viewportBottom)
                                    width: Math.min(360, root.width - 16)
                                    contentItem: Text {
                                        text: vaultStatus.text
                                        color: statusTip.palette.toolTipText
                                        textFormat: Text.PlainText
                                        wrapMode: Text.Wrap
                                    }
                                }
                            }
                        }
                    }
                }

                // 2b. My Playlists (Smart & Local Studio — full parity with retired ChannelDrawer)
                ColumnLayout {
                    visible: root.channelsSubTab === "playlists"
                    Layout.fillWidth: true
                    Layout.fillHeight: true
                    Layout.leftMargin: 12
                    Layout.rightMargin: 12
                    Layout.bottomMargin: 12
                    spacing: 8

                    RowLayout {
                        Layout.fillWidth: true
                        spacing: 6

                        SearchField {
                            id: playlistSearchField
                            Layout.fillWidth: true
                            iconName: "search"
                            placeholderText: qsTr("Filter playlists...")
                            onTextChanged: backend.filteredChannels.searchQuery = text
                        }

                        IconButton {
                            iconName: "folder"
                            iconSize: 13
                            buttonSize: 30
                            circular: true
                            tooltip: qsTr("Sync Local Studio Videos")
                            onClicked: backend.syncLocalStudioPlaylists(false)
                        }

                        IconButton {
                            iconName: "plus"
                            iconSize: 13
                            buttonSize: 30
                            circular: true
                            tooltip: qsTr("Add M3U or aimvc:// Link (A)")
                            onClicked: root.openAddPlaylistRequested()
                        }

                        IconButton {
                            visible: backend.canUndoPlaylist
                            iconName: "undo-2"
                            iconSize: 13
                            buttonSize: 30
                            circular: true
                            tooltip: qsTr("Undo: %1").arg(backend.undoLabel)
                            onClicked: backend.undoLastPlaylistChange()
                        }
                    }

                    ListView {
                        Layout.fillWidth: true
                        Layout.fillHeight: true
                        spacing: 6
                        clip: true
                        model: backend.filteredChannels
                        ScrollBar.vertical: ScrollBar { policy: ScrollBar.AsNeeded; width: 4 }

                        delegate: Rectangle {
                            required property string channelId
                            required property string title
                            required property string subtitle
                            required property string kind
                            required property string badge
                            required property int sourceIndex
                            visible: kind !== "mvc" && kind !== "ocme"
                            width: ListView.view.width
                            height: visible ? 54 : 0
                            radius: 10
                            readonly property bool isCurrent: channelId === backend.currentChannelId
                            color: isCurrent
                                   ? theme.accentSoft
                                   : (plMouse.containsMouse ? Qt.rgba(1, 1, 1, 0.07) : Qt.rgba(1, 1, 1, 0.035))
                            border.width: 1
                            border.color: isCurrent ? theme.accent : Qt.rgba(1, 1, 1, 0.08)

                            RowLayout {
                                anchors.fill: parent
                                anchors.leftMargin: 10
                                anchors.rightMargin: 8
                                spacing: 8

                                ColumnLayout {
                                    Layout.fillWidth: true
                                    Layout.minimumWidth: 0
                                    spacing: 2

                                    Text {
                                        Layout.fillWidth: true
                                        textFormat: Text.PlainText
                                        text: title
                                        font.family: Tokens.sansFamily
                                        font.pixelSize: 12
                                        font.weight: Font.DemiBold
                                        color: theme.foreground
                                        elide: Text.ElideRight
                                    }

                                    Text {
                                        Layout.fillWidth: true
                                        textFormat: Text.PlainText
                                        text: subtitle
                                        font.family: Tokens.sansFamily
                                        font.pixelSize: 10
                                        color: theme.mutedText
                                        elide: Text.ElideRight
                                    }
                                }

                                IconButton {
                                    visible: kind === "smart" && (plMouse.containsMouse || isCurrent)
                                    iconName: "edit-3"
                                    iconSize: 12
                                    buttonSize: 24
                                    circular: true
                                    tooltip: qsTr("Edit Playlist")
                                    onClicked: root.openPlaylistEditorRequested(channelId)
                                }

                                IconButton {
                                    visible: kind === "smart" && (plMouse.containsMouse || isCurrent)
                                    iconName: "share-2"
                                    iconSize: 12
                                    buttonSize: 24
                                    circular: true
                                    tooltip: qsTr("Share Playlist")
                                    onClicked: root.openSharePlaylistRequested(channelId)
                                }
                            }

                            MouseArea {
                                id: plMouse
                                anchors.fill: parent
                                anchors.rightMargin: kind === "smart" ? 56 : 0
                                hoverEnabled: true
                                cursorShape: Qt.PointingHandCursor
                                onClicked: backend.tuneChannel(sourceIndex)
                                onDoubleClicked: {
                                    if (kind === "smart")
                                        root.openPlaylistEditorRequested(channelId)
                                }
                            }
                        }
                    }
                }

                // 2c. Community Playlist Hub (Search, Import, Rate, Comment)
                ColumnLayout {
                    visible: root.channelsSubTab === "community"
                    Layout.fillWidth: true
                    Layout.fillHeight: true
                    Layout.leftMargin: 12
                    Layout.rightMargin: 12
                    Layout.bottomMargin: 12
                    spacing: 8

                    SearchField {
                        id: communitySearchField
                        Layout.fillWidth: true
                        iconName: "search"
                        placeholderText: qsTr("Search community playlists...")
                        onAccepted: backend.refreshCommunityPlaylists(text, "", "", false, "trending")
                    }

                    ListView {
                        Layout.fillWidth: true
                        Layout.fillHeight: true
                        spacing: 7
                        clip: true
                        model: backend.communityPlaylists
                        ScrollBar.vertical: ScrollBar { policy: ScrollBar.AsNeeded; width: 4 }

                        delegate: Rectangle {
                            id: commCard
                            required property var modelData
                            readonly property string plId: modelData.id || ""
                            readonly property bool expanded: root.expandedCommunityId === plId
                            width: ListView.view.width
                            implicitHeight: commCol.implicitHeight + 18
                            radius: 10
                            color: Qt.rgba(1, 1, 1, 0.04)
                            border.width: 1
                            border.color: expanded ? theme.accentGlow : Qt.rgba(1, 1, 1, 0.08)

                            ColumnLayout {
                                id: commCol
                                anchors.fill: parent
                                anchors.margins: 9
                                spacing: 5

                                Text {
                                    Layout.fillWidth: true
                                    textFormat: Text.PlainText
                                    text: modelData.title || ""
                                    font.family: Tokens.sansFamily
                                    font.pixelSize: 12
                                    font.weight: Font.DemiBold
                                    color: theme.foreground
                                    elide: Text.ElideRight
                                }

                                Text {
                                    visible: (modelData.description || "").length > 0
                                    Layout.fillWidth: true
                                    textFormat: Text.PlainText
                                    text: modelData.description || ""
                                    font.family: Tokens.sansFamily
                                    font.pixelSize: 10
                                    color: theme.secondaryText
                                    wrapMode: Text.Wrap
                                    maximumLineCount: expanded ? 4 : 2
                                    elide: Text.ElideRight
                                }

                                Text {
                                    Layout.fillWidth: true
                                    textFormat: Text.PlainText
                                    text: qsTr("%1 tracks · @%2")
                                          .arg(modelData.trackCount || 0)
                                          .arg(modelData.authorHandle || "omarchyrocks")
                                    font.family: Tokens.monoFamily
                                    font.pixelSize: 10
                                    color: theme.mutedText
                                    elide: Text.ElideRight
                                }

                                RowLayout {
                                    Layout.fillWidth: true
                                    spacing: 6

                                    ActionButton {
                                        variant: "primary"
                                        iconName: "play"
                                        text: qsTr("Import & Watch")
                                        onClicked: backend.importCommunityPlaylist(commCard.plId, true)
                                    }

                                    ActionButton {
                                        variant: "ghost"
                                        iconName: "star"
                                        text: expanded ? qsTr("Hide") : qsTr("Discuss")
                                        onClicked: {
                                            if (expanded) {
                                                root.expandedCommunityId = ""
                                            } else {
                                                root.expandedCommunityId = commCard.plId
                                                backend.loadCommunityComments(commCard.plId)
                                            }
                                        }
                                    }
                                }

                                ColumnLayout {
                                    visible: expanded
                                    Layout.fillWidth: true
                                    spacing: 4

                                    RowLayout {
                                        visible: backend.enrolled
                                        spacing: 4
                                        Text {
                                            textFormat: Text.PlainText
                                            text: qsTr("Rate:")
                                            font.family: Tokens.monoFamily
                                            font.pixelSize: 10
                                            color: theme.mutedText
                                        }
                                        Repeater {
                                            model: [1, 2, 3, 4, 5]
                                            IconButton {
                                                required property int modelData
                                                iconName: "star"
                                                iconSize: 12
                                                buttonSize: 22
                                                circular: true
                                                onClicked: backend.rateCommunityPlaylist(commCard.plId, modelData)
                                            }
                                        }
                                    }

                                    Repeater {
                                        model: expanded ? backend.communityComments : []
                                        Text {
                                            required property var modelData
                                            Layout.fillWidth: true
                                            textFormat: Text.PlainText
                                            text: "@" + (modelData.authorHandle || "member") + ": " + (modelData.body || "")
                                            font.family: Tokens.sansFamily
                                            font.pixelSize: 10
                                            color: theme.secondaryText
                                            wrapMode: Text.Wrap
                                        }
                                    }
                                }
                            }
                        }
                    }

                    Text {
                        visible: backend.communityPlaylists.length === 0
                        Layout.fillWidth: true
                        horizontalAlignment: Text.AlignHCenter
                        textFormat: Text.PlainText
                        text: backend.communityLoading
                              ? qsTr("Loading Community Hub...")
                              : (backend.communityError.length > 0 ? backend.communityError : qsTr("No playlists found."))
                        font.family: Tokens.sansFamily
                        font.pixelSize: 11
                        color: theme.mutedText
                        wrapMode: Text.Wrap
                    }
                }
            }

            // =============================================================
            // TAB 3: EMBEDDED BEZZ AI VJ CO-DRIVE
            // =============================================================
            Item {
                visible: root.activeTab === "bezz"
                Layout.fillWidth: true
                Layout.fillHeight: true

                BezzRail {
                    id: bezzEmbedded
                    objectName: "bezzRail"
                    anchors.fill: parent
                    embedded: true
                    open: root.open && root.activeTab === "bezz"
                    backdropSource: null
                    onCloseRequested: root.closeRequested()
                    onOpenConsentRequested: root.openConsentRequested()
                    onEditPlaylistRequested: function(channelId) { root.openPlaylistEditorRequested(channelId) }
                    onSharePlaylistRequested: function(channelId) { root.openSharePlaylistRequested(channelId) }
                }
            }
        }
    }
}
