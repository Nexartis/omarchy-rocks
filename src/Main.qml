import QtQuick
import QtQuick.Controls.Basic as Basic
import QtQuick.Layouts
import QtQuick.Window
import OmarchyUI
import Omarchy.UI 1.0 as KitUI
import "views"

Basic.ApplicationWindow {
    id: win
    width: 1280
    height: 760
    minimumWidth: compactShell ? 260 : 440
    minimumHeight: compactShell ? 146 : 340
    visible: true
    title: backend.currentTitle.length > 0
           ? (backend.currentTitle + " — Omarchy Rocks")
           : "Omarchy Rocks"
    color: theme.chassis
    flags: Qt.Window

    readonly property bool rightToLeft: Qt.application.layoutDirection === Qt.RightToLeft
    readonly property bool compactShell: desktopWin.compactShell
    readonly property bool isFullscreen: win.visibility === Window.FullScreen
    readonly property bool singleDrawerMode: width < 900
    readonly property real responsiveScale: Math.max(0.86, Math.min(1.25, Math.min(width / 1280.0, height / 760.0)))

    Binding {
        target: Tokens
        property: "uiScale"
        value: Math.max(0.76, Math.min(1.55, win.responsiveScale * backend.uiZoom))
    }

    Binding {
        target: KitUI.Tokens
        property: "themeSource"
        value: theme
    }

    Binding {
        target: KitUI.Tokens
        property: "uiScale"
        value: Math.max(0.76, Math.min(1.55, win.responsiveScale * backend.uiZoom))
    }

    property bool statsOpen: false
    property bool minimalMode: false
    // Opens directly on the Living Launch Screen (centered floating player over living themed backdrop).
    property bool ambientHomeActive: true

    property bool rightDrawerOpen: false
    property string rightDrawerTab: "channels" // "explorer" | "channels" | "bezz"
    property bool drawerPinned: false
    property bool fullAppQuickZapOpen: false
    property bool _fullAppQuickZapByHover: false
    property bool minimalQuickZapOpen: false
    property bool _minimalQuickZapByHover: false

    property bool _drawerWasOpenBeforeMinimal: false
    property string _drawerTabBeforeMinimal: "channels"
    property bool _statsWasOpenBeforeMinimal: false
    property bool _minimalBeforeFullscreen: false

    readonly property bool minimalPresentation: (win.minimalMode || win.isFullscreen) && !win.compactShell
    readonly property bool fullAppChromeActive: !win.minimalPresentation && !win.compactShell
    readonly property bool drawerOpen: win.rightDrawerOpen && win.rightDrawerTab !== "bezz"
    readonly property bool bezzOpen: win.rightDrawerOpen && win.rightDrawerTab === "bezz"
    readonly property bool quickSwitcherOpen: (win.fullAppChromeActive && win.fullAppQuickZapOpen)
                                            || (win.minimalPresentation && win.minimalQuickZapOpen)

    property bool zapOsdVisible: false
    property bool volOsdVisible: false
    property bool seekOsdVisible: false
    property string seekOsdText: ""
    property int savedWidth: 1180
    property int savedHeight: 700
    readonly property bool bezzActive: win.bezzOpen && !win.compactShell

    onIsFullscreenChanged: {
        if (!isFullscreen) {
            win.minimalMode = win._minimalBeforeFullscreen
            win._minimalBeforeFullscreen = false
        }
    }

    readonly property bool modalOpen: addSheet.opened || settingsSheet.opened || helpSheet.opened
                                      || commandPalette.opened || bezzConsentSheet.opened
                                      || playlistEditorSheet.opened || sharePlaylistSheet.opened
                                      || importPlaylistSheet.opened || enrollSheet.opened
                                      || castSheet.opened || shareVideoSheet.opened
                                      || bezz.hasPendingExceptionGate || bezz.hasPendingElicitation
    readonly property bool typing: modalOpen || glassDrawer.typingActive

    function clearSavedMinimalChrome() {
        win._drawerWasOpenBeforeMinimal = false
        win._statsWasOpenBeforeMinimal = false
    }

    function restoreSavedMinimalChrome() {
        if (win._drawerWasOpenBeforeMinimal) {
            win.rightDrawerTab = win._drawerTabBeforeMinimal
            if (win.rightDrawerTab === "bezz")
                bezz.ensureAgentReady()
            win.rightDrawerOpen = true
        }
        win.statsOpen = win._statsWasOpenBeforeMinimal
        clearSavedMinimalChrome()
    }

    function ensureExpandedShell() {
        if (desktopWin.compactShell)
            toggleCompactShell()
    }

    function ensureFullAppShell() {
        ensureExpandedShell()
        if (win.visibility === Window.FullScreen) {
            win._minimalBeforeFullscreen = false
            win.minimalMode = false
            clearSavedMinimalChrome()
            win.showNormal()
        } else if (win.minimalMode) {
            win.minimalMode = false
            clearSavedMinimalChrome()
        }
        win.minimalQuickZapOpen = false
    }

    function openDrawerTab(tabId) {
        ensureFullAppShell()
        if (tabId === "bezz")
            bezz.ensureAgentReady()
        win.fullAppQuickZapOpen = false
        win.rightDrawerTab = tabId
        win.rightDrawerOpen = true
    }

    function openVaultTab(playLatest) {
        openDrawerTab("channels")
        glassDrawer.channelsSubTab = "vault"
        vault.reloadRegistry()
        if (playLatest) {
            win.ambientHomeActive = false
            vault.playLatest()
        }
    }

    Connections {
        target: backend
        function onOpenVaultRequested(playLatest) {
            win.openVaultTab(playLatest)
        }
    }

    Connections {
        target: vault
        function onPlaybackStarted() {
            win.ambientHomeActive = false
        }
    }

    function toggleDrawerTab(tabId) {
        if (win.fullAppChromeActive && win.rightDrawerOpen && win.rightDrawerTab === tabId) {
            win.rightDrawerOpen = false
        } else {
            openDrawerTab(tabId)
        }
    }

    function returnHome() {
        win.minimalMode = false
        win._minimalBeforeFullscreen = false
        clearSavedMinimalChrome()
        win.rightDrawerOpen = false
        win.fullAppQuickZapOpen = false
        win.minimalQuickZapOpen = false
        win.statsOpen = false
        if (win.visibility === Window.FullScreen)
            win.showNormal()
        if (desktopWin.compactShell)
            toggleCompactShell()
        win.ambientHomeActive = true
        backend.returnHome()
    }

    function toggleCompactShell() {
        if (!desktopWin.compactShell) {
            if (!backend.playbackRequested)
                return
            const wasFullscreen = (win.visibility === Window.FullScreen)
            const videoSrc = stage.activeVideoFrame
            const localPt = (stage.videoInHome && videoSrc)
                            ? videoSrc.mapToItem(win.contentItem, 0, 0)
                            : videoViewport.mapToItem(win.contentItem, 0, 0)
            const localW = (stage.videoInHome && videoSrc) ? videoSrc.width : videoViewport.width
            const localH = (stage.videoInHome && videoSrc) ? videoSrc.height : videoViewport.height
            const collapseX = wasFullscreen ? Math.round(win.width * 0.25) : Math.round(localPt.x)
            const collapseY = wasFullscreen ? Math.round(win.height * 0.25) : Math.round(localPt.y)
            const collapseW = wasFullscreen ? Math.min(640, Math.max(360, Math.round(win.width * 0.45))) : Math.max(260, Math.round(localW))
            const collapseH = wasFullscreen ? Math.round(collapseW * 9.0 / 16.0) : Math.max(146, Math.round(localH))
            if (wasFullscreen)
                win.showNormal()
            win.minimalMode = false
            win._minimalBeforeFullscreen = false
            clearSavedMinimalChrome()
            win.rightDrawerOpen = false
            win.fullAppQuickZapOpen = false
            win.minimalQuickZapOpen = false
            win.statsOpen = false
            backend.returnHome()
            desktopWin.collapseToPlayer(win, collapseX, collapseY, collapseW, collapseH)
        } else {
            if (win.visibility === Window.FullScreen)
                win.showNormal()
            const expSz = desktopWin.contextualExpandedSize(win.width, win.height)
            const chromeH = win.minimalMode ? 0 : topChromeBar.expandedHeight
            const dockH = win.minimalMode ? 0 : bottomControlDock.expandedHeight
            const availStageH = Math.max(180, expSz.height - chromeH - dockH)
            const tv = stage.computeTvRect(expSz.width, availStageH, true)
            backend.returnHome()
            desktopWin.expandFromPlayer(win, Math.round(tv.x), Math.round(tv.y + chromeH))
        }
    }

    function toggleMinimalMode() {
        if (desktopWin.compactShell) {
            toggleCompactShell()
            return
        }
        if (win.visibility === Window.FullScreen) {
            const targetMinimal = !win._minimalBeforeFullscreen
            win._minimalBeforeFullscreen = targetMinimal
            win.minimalQuickZapOpen = false
            win.fullAppQuickZapOpen = false
            win.minimalMode = targetMinimal
            if (!targetMinimal) {
                restoreSavedMinimalChrome()
            } else {
                win._drawerWasOpenBeforeMinimal = false
                win._statsWasOpenBeforeMinimal = win.statsOpen
                win.rightDrawerOpen = false
                win.statsOpen = false
            }
            win.showNormal()
            return
        }
        if (!win.minimalMode) {
            win._drawerWasOpenBeforeMinimal = win.rightDrawerOpen
            win._drawerTabBeforeMinimal = win.rightDrawerTab
            win._statsWasOpenBeforeMinimal = win.statsOpen
            win.rightDrawerOpen = false
            win.fullAppQuickZapOpen = false
            win.minimalQuickZapOpen = false
            win.statsOpen = false
            win.minimalMode = true
        } else {
            win.minimalMode = false
            win.minimalQuickZapOpen = false
            win.fullAppQuickZapOpen = false
            restoreSavedMinimalChrome()
        }
    }

    function toggleFullscreen() {
        if (win.visibility === Window.FullScreen) {
            win.showNormal()
        } else {
            if (desktopWin.compactShell)
                desktopWin.exitCompactForFullscreen(win)
            else
                desktopWin.cancelPendingDispatch()
            win._minimalBeforeFullscreen = win.minimalMode
            win.rightDrawerOpen = false
            win.fullAppQuickZapOpen = false
            win.minimalQuickZapOpen = false
            win.showFullScreen()
        }
    }

    function toggleMiniMode() {
        toggleCompactShell()
    }

    function moveQuickSwitcher(delta) {
        if (win.minimalPresentation && win.minimalQuickZapOpen)
            minimalStageOverlay.switcherMenu.moveSelection(delta)
        else if (win.fullAppChromeActive && win.fullAppQuickZapOpen)
            dockedQuickZapMenu.moveSelection(delta)
    }

    function tuneQuickSwitcherSelection() {
        if (win.minimalPresentation && win.minimalQuickZapOpen)
            minimalStageOverlay.switcherMenu.tuneSelected()
        else if (win.fullAppChromeActive && win.fullAppQuickZapOpen)
            dockedQuickZapMenu.tuneSelected()
    }

    function playThemeDefault() {
        backend.tuneSkinDefault(skin.defaultChannelId, skin.defaultItemId, skin.defaultTitle,
                                skin.defaultCreator, skin.defaultSourceUri, skin.defaultConnector,
                                skin.defaultDurationSec)
    }

    function watchFirst() {
        playThemeDefault()
    }

    function nudgePlayerVolume(delta) {
        backend.adjustVolume(delta)
        if (!win.fullAppChromeActive) {
            win.volOsdVisible = true
            volOsdTimer.restart()
        }
    }

    function togglePlayPause() {
        if (!backend.playbackRequested) {
            watchFirst()
            return
        }
        stage.togglePlayPauseSignal()
    }

    function runPaletteAction(actionId, payload) {
        if (actionId === "tune") {
            backend.tuneChannel(parseInt(payload, 10))
            win.rightDrawerOpen = false
            win.fullAppQuickZapOpen = false
            win.minimalQuickZapOpen = false
        } else if (actionId === "guide") {
            win.toggleDrawerTab("channels")
        } else if (actionId === "quickZap") {
            if (win.compactShell) {
                win.ensureExpandedShell()
                win.rightDrawerOpen = false
                win._fullAppQuickZapByHover = false
                win.fullAppQuickZapOpen = true
            } else if (win.fullAppChromeActive) {
                win.rightDrawerOpen = false
                win._fullAppQuickZapByHover = false
                win.fullAppQuickZapOpen = !win.fullAppQuickZapOpen
            } else {
                win._minimalQuickZapByHover = false
                win.minimalQuickZapOpen = !win.minimalQuickZapOpen
            }
        } else if (actionId === "bezz") {
            win.toggleDrawerTab("bezz")
        } else if (actionId === "bezzSurprise") {
            win.openDrawerTab("bezz")
            bezz.surpriseMe()
        } else if (actionId === "bezzGrant") {
            bezzConsentSheet.openOnTab("permissions")
        } else if (actionId === "agentsTrust") {
            bezzConsentSheet.openOnTab("trust")
        } else if (actionId === "enroll") {
            enrollSheet.open()
        } else if (actionId === "resetVolume") {
            backend.resetVolumeUnity()
            if (!win.fullAppChromeActive) {
                win.volOsdVisible = true
                volOsdTimer.restart()
            }
        } else if (actionId === "restoreDefaults") {
            backend.restoreDefaultSmartChannels()
        } else if (actionId === "syncLocalStudio") {
            backend.syncLocalStudioPlaylists(false)
        } else if (actionId === "cast") {
            castSheet.open()
        } else if (actionId === "shareVideo") {
            shareVideoSheet.open()
        } else if (actionId === "askBezz") {
            win.openDrawerTab("bezz")
            bezz.sendMessage(payload)
        } else if (actionId === "newPlaylist") {
            const newId = backend.createPlaylist(qsTr("My Playlist"))
            if (newId.length > 0 && backend.openPlaylistEditor(newId))
                playlistEditorSheet.open()
        } else if (actionId === "editActivePlaylist") {
            if (backend.currentIsSmart && backend.openPlaylistEditor(backend.currentChannelId))
                playlistEditorSheet.open()
        } else if (actionId === "shareActivePlaylist") {
            if (backend.currentIsSmart)
                sharePlaylistSheet.openForChannel(backend.currentChannelId)
        } else if (actionId === "undoPlaylist") {
            backend.undoLastPlaylistChange()
        } else if (actionId === "ambient") {
            backend.ambientMode = !backend.ambientMode
        } else if (actionId === "stats") {
            if (!win.compactShell)
                win.statsOpen = !win.statsOpen
        } else if (actionId === "mini") {
            win.toggleCompactShell()
        } else if (actionId === "fullscreen") {
            win.toggleFullscreen()
        } else if (actionId === "fillScreen") {
            backend.fillScreen = !backend.fillScreen
        } else if (actionId === "home") {
            win.returnHome()
        } else if (actionId === "minimalMode" || actionId === "zenMode") {
            win.toggleMinimalMode()
        } else if (actionId === "reload") {
            backend.reloadCurrent()
        } else if (actionId === "addM3u") {
            addSheet.open()
        } else if (actionId === "settings") {
            settingsSheet.open()
        } else if (actionId === "shortcuts") {
            helpSheet.open()
        } else if (actionId === "switchSkin") {
            if (skin.setActiveSkinId(payload)) {
                backend.showToast(qsTr("Skin: %1").arg(skin.activeSkinName), "success")
                win.playThemeDefault()
            }
        }
    }

    // Open Safe Import Preview, auto-expand if playback stops while minimized, handle MPRIS/MCP
    // Play when stopped, and flash retro-modern Channel Zap OSD on channel switch in Minimal/Fullscreen.
    Connections {
        target: backend
        function onImportPreviewReady() {
            win.ensureExpandedShell()
            importPlaylistSheet.open()
        }
        function onStreamChanged() {
            if (!backend.playbackRequested && desktopWin.compactShell)
                win.ensureExpandedShell()
        }
        function onExternalPlayRequested() {
            if (!backend.playbackRequested)
                win.watchFirst()
        }
        function onExternalPlayPauseRequested() {
            if (!backend.playbackRequested)
                win.watchFirst()
        }
        function onCurrentChannelChanged() {
            if (backend.playbackRequested && win.minimalPresentation && backend.currentTitle.length > 0 && !win.compactShell) {
                win.zapOsdVisible = true
                zapOsdTimer.restart()
            }
        }
    }

    Timer {
        id: zapOsdTimer
        interval: 2200
        onTriggered: win.zapOsdVisible = false
    }

    Timer {
        id: volOsdTimer
        interval: 1300
        onTriggered: win.volOsdVisible = false
    }

    Timer {
        id: seekOsdTimer
        interval: 1000
        onTriggered: win.seekOsdVisible = false
    }

    // Keyboard shortcuts (single-key disabled while typing in search or dialogs).
    Shortcut { sequence: "Ctrl+K"; enabled: !win.modalOpen || commandPalette.opened; onActivated: { if (!commandPalette.opened) win.ensureExpandedShell(); commandPalette.opened ? commandPalette.close() : commandPalette.open() } }
    Shortcut { sequence: "Ctrl+J"; enabled: !win.modalOpen; onActivated: win.toggleDrawerTab("bezz") }
    Shortcut { sequence: "Ctrl+Z"; enabled: !win.typing && backend.canUndoPlaylist; onActivated: backend.undoLastPlaylistChange() }
    Shortcut { sequence: "Ctrl++"; onActivated: backend.zoomIn() }
    Shortcut { sequence: "Ctrl+="; onActivated: backend.zoomIn() }
    Shortcut { sequence: "Ctrl+-"; onActivated: backend.zoomOut() }
    Shortcut { sequence: "Ctrl+0"; onActivated: backend.resetZoom() }
    Shortcut { sequence: "Shift+J"; enabled: !win.typing; onActivated: { win.ensureExpandedShell(); bezzConsentSheet.open() } }
    Shortcut { sequence: "J"; enabled: !win.typing; onActivated: win.toggleDrawerTab("bezz") }
    Shortcut {
        sequence: "E"
        enabled: !win.typing
        onActivated: {
            win.ensureExpandedShell()
            if (backend.currentIsSmart && backend.openPlaylistEditor(backend.currentChannelId))
                playlistEditorSheet.open()
            else
                win.toggleDrawerTab("explorer")
        }
    }
    Shortcut { sequence: "Shift+N"; enabled: !win.typing; onActivated: backend.skipSmartTrack() }
    Shortcut { sequence: "Shift+P"; enabled: !win.typing; onActivated: backend.previousSmartTrack() }
    Shortcut { sequence: "/"; enabled: !win.typing; onActivated: { win.openDrawerTab("channels"); glassDrawer.focusChannelsSearch() } }
    Shortcut { sequence: "G"; enabled: !win.typing; onActivated: win.toggleDrawerTab("channels") }
    Shortcut { sequence: "V"; enabled: !win.typing; onActivated: win.openVaultTab(false) }
    Shortcut { sequence: "B"; enabled: !win.typing; onActivated: backend.ambientMode = !backend.ambientMode }
    Shortcut { sequence: "I"; enabled: !win.typing && !win.compactShell; onActivated: win.statsOpen = !win.statsOpen }
    Shortcut { sequence: "P"; enabled: !win.typing; onActivated: win.toggleCompactShell() }
    Shortcut { sequence: "F"; enabled: !win.typing; onActivated: win.toggleFullscreen() }
    Shortcut { sequence: "1"; enabled: !win.typing; onActivated: backend.tuneOcmeNumber(1) }
    Shortcut { sequence: "2"; enabled: !win.typing; onActivated: backend.tuneOcmeNumber(2) }
    Shortcut { sequence: "3"; enabled: !win.typing; onActivated: backend.tuneOcmeNumber(3) }
    Shortcut { sequence: "4"; enabled: !win.typing; onActivated: backend.tuneOcmeNumber(4) }
    Shortcut { sequence: "5"; enabled: !win.typing; onActivated: backend.tuneOcmeNumber(5) }
    Shortcut { sequence: "6"; enabled: !win.typing; onActivated: backend.tuneOcmeNumber(6) }
    Shortcut { sequence: "7"; enabled: !win.typing; onActivated: backend.tuneOcmeNumber(7) }
    Shortcut { sequence: "8"; enabled: !win.typing; onActivated: backend.tuneOcmeNumber(8) }
    Shortcut { sequence: "9"; enabled: !win.typing; onActivated: backend.tuneOcmeNumber(9) }
    Shortcut { sequence: "Alt+0"; enabled: !win.typing; onActivated: backend.tuneOcmeNumber(10) }
    Shortcut {
        sequence: "T"
        enabled: !win.typing
        onActivated: {
            skin.cycleNextSkin()
            backend.showToast(qsTr("Theme: %1").arg(skin.activeSkinName), "success")
        }
    }
    Shortcut {
        sequence: "H"
        enabled: !win.typing
        onActivated: {
            if (win.fullAppChromeActive)
                win.ambientHomeActive = !win.ambientHomeActive
            else
                win.returnHome()
        }
    }
    Shortcut { sequence: "X"; enabled: !win.typing; onActivated: win.toggleMinimalMode() }
    Shortcut { sequence: "Z"; enabled: !win.typing; onActivated: backend.fillScreen = !backend.fillScreen }
    Shortcut {
        sequence: "M"
        enabled: !win.typing
        onActivated: {
            backend.muted = !backend.muted
            if (!win.fullAppChromeActive) {
                win.volOsdVisible = true
                volOsdTimer.restart()
            }
        }
    }
    Shortcut { sequence: "="; enabled: !win.typing; onActivated: win.nudgePlayerVolume(0.05) }
    Shortcut { sequence: "+"; enabled: !win.typing; onActivated: win.nudgePlayerVolume(0.05) }
    Shortcut { sequence: "-"; enabled: !win.typing; onActivated: win.nudgePlayerVolume(-0.05) }
    Shortcut {
        sequence: "0"
        enabled: !win.typing
        onActivated: {
            backend.resetVolumeUnity()
            if (!win.fullAppChromeActive) {
                win.volOsdVisible = true
                volOsdTimer.restart()
            }
        }
    }
    Shortcut { sequence: "R"; enabled: !win.typing; onActivated: backend.reloadCurrent() }
    Shortcut { sequence: "A"; enabled: !win.typing; onActivated: { win.ensureExpandedShell(); addSheet.open() } }
    Shortcut { sequence: "Shift+M"; enabled: !win.typing; onActivated: bezz.dropScreeningMarker("note", "general", "") }
    Shortcut { sequence: "Shift+1"; enabled: !win.typing; onActivated: bezz.dropScreeningMarker("approved", "general", "") }
    Shortcut { sequence: "Shift+2"; enabled: !win.typing; onActivated: bezz.dropScreeningMarker("needs_fix", "general", "") }
    Shortcut { sequence: "Shift+3"; enabled: !win.typing; onActivated: bezz.dropScreeningMarker("rejected", "general", "") }
    Shortcut { sequence: "C"; enabled: !win.typing; onActivated: { if (!castSheet.opened) win.ensureExpandedShell(); castSheet.opened ? castSheet.close() : castSheet.open() } }
    Shortcut { sequence: "U"; enabled: !win.typing; onActivated: { if (!shareVideoSheet.opened) win.ensureExpandedShell(); shareVideoSheet.opened ? shareVideoSheet.close() : shareVideoSheet.open() } }
    Shortcut { sequence: "S"; enabled: !win.typing; onActivated: { win.ensureExpandedShell(); settingsSheet.open() } }
    Shortcut { sequence: "?"; enabled: !win.typing; onActivated: { if (!helpSheet.opened) win.ensureExpandedShell(); helpSheet.opened ? helpSheet.close() : helpSheet.open() } }
    Shortcut { sequence: "Space"; enabled: !win.typing; onActivated: win.togglePlayPause() }

    // Quick Channel Switcher keyboard navigation when open
    Shortcut { sequence: "Up"; enabled: !win.typing && win.quickSwitcherOpen; onActivated: win.moveQuickSwitcher(-1) }
    Shortcut { sequence: "Down"; enabled: !win.typing && win.quickSwitcherOpen; onActivated: win.moveQuickSwitcher(1) }
    Shortcut { sequence: "Return"; enabled: !win.typing && win.quickSwitcherOpen; onActivated: win.tuneQuickSwitcherSelection() }
    Shortcut { sequence: "Enter"; enabled: !win.typing && win.quickSwitcherOpen; onActivated: win.tuneQuickSwitcherSelection() }

    Shortcut {
        sequence: "Return"
        enabled: !win.typing && !win.quickSwitcherOpen && backend.totalChannelCount > 0 && (!backend.playbackRequested || win.rightDrawerOpen)
        onActivated: {
            if (backend.currentIndex < 0)
                backend.tuneChannel(0)
            else
                backend.tuneChannel(backend.currentIndex)
            win.rightDrawerOpen = false
        }
    }
    Shortcut { sequence: "Up"; enabled: !win.typing && !win.quickSwitcherOpen; onActivated: backend.previousChannel() }
    Shortcut { sequence: "Down"; enabled: !win.typing && !win.quickSwitcherOpen; onActivated: backend.nextChannel() }
    Shortcut { sequence: "PgUp"; enabled: !win.typing; onActivated: backend.previousChannel() }
    Shortcut { sequence: "PgDown"; enabled: !win.typing; onActivated: backend.nextChannel() }
    Shortcut { sequence: "Left"; enabled: !win.typing && backend.mediaSeekable && !backend.currentLive; onActivated: stage.seekDeltaMsSignal(-10000) }
    Shortcut { sequence: "Right"; enabled: !win.typing && backend.mediaSeekable && !backend.currentLive; onActivated: stage.seekDeltaMsSignal(10000) }
    Shortcut { sequence: "Shift+Left"; enabled: !win.typing && backend.mediaSeekable && !backend.currentLive; onActivated: stage.seekDeltaMsSignal(-30000) }
    Shortcut { sequence: "Shift+Right"; enabled: !win.typing && backend.mediaSeekable && !backend.currentLive; onActivated: stage.seekDeltaMsSignal(30000) }
    Shortcut { sequence: "["; enabled: !win.typing && backend.mediaSeekable && !backend.currentLive; onActivated: backend.stepPlaybackRate(-1) }
    Shortcut { sequence: "]"; enabled: !win.typing && backend.mediaSeekable && !backend.currentLive; onActivated: backend.stepPlaybackRate(1) }
    Shortcut { sequence: "V"; enabled: !win.typing && stage.subtitleCount > 0; onActivated: stage.toggleSubtitlesSignal() }

    // Modals close themselves in true stacking order via Popup.CloseOnEscape when modalOpen is true.
    // Outside modals: (2) close TopRightChannelMenu -> (3) close unpinned rightDrawerOpen ->
    // (4) exit isFullscreen -> (5) exit minimalMode -> (6) exit compactShell.
    Shortcut {
        sequence: "Escape"
        enabled: !win.modalOpen
        onActivated: {
            if (win.quickSwitcherOpen) {
                win.fullAppQuickZapOpen = false
                win.minimalQuickZapOpen = false
            } else if (win.fullAppChromeActive && win.rightDrawerOpen && !win.drawerPinned) {
                win.rightDrawerOpen = false
            } else if (win.visibility === Window.FullScreen) {
                win.showNormal()
            } else if (win.minimalMode) {
                win.toggleMinimalMode()
            } else if (win.compactShell) {
                win.toggleCompactShell()
            }
        }
    }
    Shortcut { sequence: "Q"; enabled: !win.typing; onActivated: Qt.quit() }

    // =========================================================================
    // ZERO-OVERLAP OUTER CHROME & SPLIT ARCHITECTURE
    // Full App Mode: TopChromeBar (48px) -> [videoViewport | rightPanelSlot] -> BottomControlDock (66px/78px)
    // Minimal / Fullscreen / Detached PiP: Chrome slides cleanly to 0px -> 100% full-bleed video!
    // =========================================================================
    Item {
        id: outerShellLayout
        anchors.fill: parent

        TopChromeBar {
            id: topChromeBar
            objectName: "topChromeBar"
            anchors.top: parent.top
            anchors.left: parent.left
            anchors.right: parent.right
            height: animatedHeight
            active: win.fullAppChromeActive
            launchStageActive: win.ambientHomeActive
            drawerOpen: win.rightDrawerOpen
            activeDrawerTab: win.rightDrawerTab
            quickZapOpen: win.fullAppQuickZapOpen
            quickZapOpenedByHover: win._fullAppQuickZapByHover
            externalListHovered: dockedQuickZapMenu.anyHovered || rightPanelSlotHover.hovered
            isPlaying: stage.isPlaying
            isBuffering: stage.isBuffering
            onToggleLaunchStageRequested: win.ambientHomeActive = !win.ambientHomeActive
            onToggleDrawerTabRequested: function(tabId) { win.toggleDrawerTab(tabId) }
            onToggleQuickZapRequested: {
                if (!win.fullAppQuickZapOpen)
                    win.rightDrawerOpen = false
                win._fullAppQuickZapByHover = false
                win.fullAppQuickZapOpen = !win.fullAppQuickZapOpen
            }
            onOpenQuickZapByHoverRequested: {
                win.rightDrawerOpen = false
                win._fullAppQuickZapByHover = true
                win.fullAppQuickZapOpen = true
            }
            onCloseQuickZapRequested: win.fullAppQuickZapOpen = false
            onCycleSkinRequested: {
                skin.cycleNextSkin()
                backend.showToast(qsTr("Theme: %1").arg(skin.activeSkinName), "success")
            }
            onOpenCommandPaletteRequested: { win.ensureExpandedShell(); commandPalette.open() }
            onOpenShareVideoRequested: { win.ensureExpandedShell(); shareVideoSheet.open() }
            onOpenSettingsRequested: { win.ensureExpandedShell(); settingsSheet.open() }
            onToggleMinimalModeRequested: win.toggleMinimalMode()
        }

        Item {
            id: middleSplit
            anchors.top: topChromeBar.bottom
            anchors.bottom: bottomControlDock.top
            anchors.left: parent.left
            anchors.right: parent.right

            readonly property bool portraitStack: win.width < 600 && win.height > win.width * 1.15
            readonly property real splitSideW: (!portraitStack && rightPanelSlot.visible) ? rightPanelSlot.animatedWidth : 0
            readonly property real splitBottomH: (portraitStack && rightPanelSlot.visible) ? rightPanelSlot.animatedHeight : 0

            // Primary Cinema Viewport (0.0 px chrome overlap in Full App Mode!)
            Rectangle {
                id: videoViewport
                objectName: "videoViewport"
                x: 0
                y: 0
                width: Math.max(0, middleSplit.width - middleSplit.splitSideW)
                height: Math.max(0, middleSplit.height - middleSplit.splitBottomH)
                color: "#040308"
                clip: true

                CinemaStage {
                    id: stage
                    anchors.fill: parent
                    clip: true
                    rightToLeft: win.rightToLeft
                    compactShell: win.compactShell
                    fullscreenMode: win.isFullscreen
                    minimalMode: win.minimalMode
                    fullAppChromeActive: win.fullAppChromeActive
                    ambientHomeActive: win.ambientHomeActive
                    tiledSideOpen: false
                    tiledBottomOpen: false
                    onWatchFirstRequested: win.watchFirst()
                    onToggleCompactShellRequested: win.toggleCompactShell()
                    onToggleFullscreenRequested: win.toggleFullscreen()
                    onStartDragWindowRequested: win.startSystemMove()
                    onOpenGuideRequested: win.openDrawerTab("channels")
                    onOpenBezzRequested: win.openDrawerTab("bezz")
                    onOpenCastRequested: { win.ensureExpandedShell(); castSheet.open() }
                    onOpenShareVideoRequested: { win.ensureExpandedShell(); shareVideoSheet.open() }
                    onOpenCommandPaletteRequested: { win.ensureExpandedShell(); commandPalette.open() }
                    onOpenSettingsRequested: { win.ensureExpandedShell(); settingsSheet.open() }
                    onTuneIndexRequested: function(idx) { backend.tuneChannel(idx) }
                    onEditPlaylistRequested: function(channelId) {
                        win.ensureExpandedShell()
                        if (backend.openPlaylistEditor(channelId))
                            playlistEditorSheet.open()
                    }
                    onVolumeWheelAdjusted: {
                        if (!win.fullAppChromeActive) {
                            win.volOsdVisible = true
                            volOsdTimer.restart()
                        }
                    }
                    onSeekFeedbackRequested: function(label) {
                        if (!win.fullAppChromeActive) {
                            win.seekOsdText = label
                            win.seekOsdVisible = true
                            seekOsdTimer.restart()
                        }
                    }
                    onStageClicked: {
                        if (win.fullAppChromeActive && win.fullAppQuickZapOpen) {
                            win.fullAppQuickZapOpen = false
                        } else if (win.fullAppChromeActive && win.rightDrawerOpen && !win.drawerPinned) {
                            win.rightDrawerOpen = false
                        } else {
                            win.togglePlayPause()
                        }
                    }
                    onStageDoubleClicked: win.toggleFullscreen()
                }
            }

            // Dedicated Zero-Overlap Right Side Panel Slot (Drawer + Docked Stats + Quick Zap)
            Item {
                id: rightPanelSlot
                objectName: "rightPanelSlot"
                clip: true

                readonly property bool panelActive: win.fullAppChromeActive
                                                    && (win.rightDrawerOpen || win.fullAppQuickZapOpen || win.statsOpen)
                readonly property int drawerTargetW: win.width < 520
                                                     ? Math.max(230, Math.round(win.width * 0.56))
                                                     : (win.width < 820 ? Math.min(340, Math.round(win.width * 0.48)) : 372)
                readonly property int quickZapTargetW: win.width < 540
                                                       ? Math.max(220, Math.round(win.width * 0.52))
                                                       : Math.min(276, Math.round(win.width * 0.48))
                readonly property int statsTargetW: win.width < 540
                                                    ? Math.max(220, Math.round(win.width * 0.50))
                                                    : Math.min(300, Math.round(win.width * 0.48))
                readonly property int activeTargetW: !panelActive
                                                     ? 0
                                                     : (win.rightDrawerOpen
                                                        ? drawerTargetW
                                                        : (win.fullAppQuickZapOpen ? quickZapTargetW : statsTargetW))
                readonly property int activeTargetH: !panelActive
                                                     ? 0
                                                     : (win.rightDrawerOpen
                                                        ? Math.min(440, Math.round(middleSplit.height * 0.56))
                                                        : (win.fullAppQuickZapOpen
                                                           ? Math.min(380, Math.round(middleSplit.height * 0.50))
                                                           : Math.min(260, Math.round(middleSplit.height * 0.38))))

                property string _visibleRightPanelKind: ""
                property bool _retainedStatsOpen: false
                property int _retainedTargetW: 0
                property int _retainedTargetH: 0

                function syncRightPanelRetention() {
                    if (win.fullAppChromeActive && win.rightDrawerOpen)
                        _visibleRightPanelKind = "drawer"
                    else if (win.fullAppChromeActive && win.fullAppQuickZapOpen)
                        _visibleRightPanelKind = "quickZap"
                    else if (win.fullAppChromeActive && win.statsOpen)
                        _visibleRightPanelKind = "stats"
                    else if (!visible)
                        _visibleRightPanelKind = ""

                    if (win.fullAppChromeActive && win.statsOpen)
                        _retainedStatsOpen = true
                    else if (panelActive || !visible)
                        _retainedStatsOpen = (win.fullAppChromeActive && win.statsOpen)

                    if (panelActive) {
                        _retainedTargetW = activeTargetW
                        _retainedTargetH = activeTargetH
                    } else if (!visible) {
                        _retainedTargetW = 0
                        _retainedTargetH = 0
                    }
                }

                property real animatedWidth: (!middleSplit.portraitStack && panelActive) ? activeTargetW : 0
                property real animatedHeight: (middleSplit.portraitStack && panelActive) ? activeTargetH : 0

                Behavior on animatedWidth {
                    enabled: !Tokens.reducedMotion
                    NumberAnimation { duration: Tokens.chromeTransitionMs; easing.type: Easing.OutCubic }
                }
                Behavior on animatedHeight {
                    enabled: !Tokens.reducedMotion
                    NumberAnimation { duration: Tokens.chromeTransitionMs; easing.type: Easing.OutCubic }
                }

                x: middleSplit.portraitStack ? 0 : Math.max(0, middleSplit.width - width)
                y: middleSplit.portraitStack ? Math.max(0, middleSplit.height - height) : 0
                width: middleSplit.portraitStack ? middleSplit.width : animatedWidth
                height: middleSplit.portraitStack ? animatedHeight : middleSplit.height
                visible: !win.compactShell && (middleSplit.portraitStack ? (animatedHeight > 0.5) : (animatedWidth > 0.5))

                onPanelActiveChanged: syncRightPanelRetention()
                onVisibleChanged: syncRightPanelRetention()
                onActiveTargetWChanged: {
                    if (panelActive)
                        _retainedTargetW = activeTargetW
                }
                onActiveTargetHChanged: {
                    if (panelActive)
                        _retainedTargetH = activeTargetH
                }
                Component.onCompleted: syncRightPanelRetention()

                Connections {
                    target: win
                    function onRightDrawerOpenChanged() { rightPanelSlot.syncRightPanelRetention() }
                    function onFullAppQuickZapOpenChanged() { rightPanelSlot.syncRightPanelRetention() }
                    function onStatsOpenChanged() { rightPanelSlot.syncRightPanelRetention() }
                    function onFullAppChromeActiveChanged() { rightPanelSlot.syncRightPanelRetention() }
                }

                HoverHandler {
                    id: rightPanelSlotHover
                    blocking: false
                }

                // Keep inner panel rendered at full target dimensions while slot animates open/closed
                Flickable {
                    id: rightPanelContent
                    objectName: "rightPanelContent"
                    // Keep both telemetry and the local Vault reachable on short tiles.
                    // The panel only scrolls when the compact drawer cannot fit below stats.
                    contentWidth: width
                    contentHeight: drawerRendered && glassDrawer.localVault
                                   ? Math.max(height, statsPanelH + glassDrawer.minimumVaultHeight)
                                   : height
                    interactive: contentHeight > height
                    flickableDirection: Flickable.VerticalFlick
                    boundsBehavior: Flickable.StopAtBounds
                    onInteractiveChanged: if (!interactive) contentY = 0
                    // Opening stats or resizing can move the focused control below the viewport.
                    onHeightChanged: Qt.callLater(revealFocus)
                    onContentHeightChanged: Qt.callLater(revealFocus)
                    function revealFocus() {
                        const item = win.activeFocusItem
                        if (!interactive || !item || !item.visible) return
                        let ancestor = item
                        while (ancestor && ancestor !== contentItem) ancestor = ancestor.parent
                        if (!ancestor || item.height > height) return
                        const top = item.mapToItem(contentItem, 0, 0).y
                        const bottom = top + item.height
                        if (top < contentY || bottom > contentY + height) {
                            cancelFlick()
                            contentY = Math.max(0, Math.min(contentHeight - height,
                                                          top < contentY ? top : bottom - height))
                        }
                    }
                    Connections {
                        target: win
                        function onActiveFocusItemChanged() { rightPanelContent.revealFocus() }
                    }
                    Basic.ScrollBar.vertical: Basic.ScrollBar {
                        policy: rightPanelContent.interactive ? Basic.ScrollBar.AlwaysOn : Basic.ScrollBar.AlwaysOff
                    }
                    x: 0
                    y: 0
                    width: middleSplit.portraitStack
                           ? rightPanelSlot.width
                           : Math.max(rightPanelSlot.width, rightPanelSlot._retainedTargetW)
                    height: middleSplit.portraitStack
                            ? Math.max(rightPanelSlot.height, rightPanelSlot._retainedTargetH)
                            : rightPanelSlot.height

                    readonly property bool quickZapRendered: (win.fullAppChromeActive && win.fullAppQuickZapOpen)
                                                             || (rightPanelSlot.visible && rightPanelSlot._visibleRightPanelKind === "quickZap")
                    readonly property bool drawerRendered: (win.fullAppChromeActive && win.rightDrawerOpen)
                                                           || (rightPanelSlot.visible && rightPanelSlot._visibleRightPanelKind === "drawer")
                    readonly property bool statsRendered: (win.fullAppChromeActive && win.statsOpen)
                                                          || (rightPanelSlot.visible && !rightPanelSlot.panelActive && rightPanelSlot._retainedStatsOpen)
                    readonly property real statsPanelH: statsRendered
                        ? (quickZapRendered
                           ? Math.min(dockedStats.implicitHeight, Math.max(0, Math.round(height * 0.42)))
                           : Math.min(dockedStats.implicitHeight, height))
                        : 0

                    // Docked Top-Right Quick Channel Switcher placed at TOP of rightPanelSlot
                    // so moving straight down from topRightChannelTrigger enters immediately.
                    TopRightChannelMenu {
                        id: dockedQuickZapMenu
                        displayMode: "list"
                        visible: rightPanelContent.quickZapRendered
                        retainWhileClosing: rightPanelSlot.visible && rightPanelSlot._visibleRightPanelKind === "quickZap"
                        isActiveList: win.fullAppChromeActive
                        open: win.fullAppQuickZapOpen && win.fullAppChromeActive
                        openedByHover: win._fullAppQuickZapByHover
                        triggerHoveredExternal: topChromeBar.switcherHovered
                        listHoveredExternal: rightPanelSlotHover.hovered
                        x: 0
                        y: 0
                        width: parent.width
                        height: Math.max(0, parent.height - rightPanelContent.statsPanelH)
                        maxListHeight: height
                        showAllChannelsFooter: true
                        onCloseRequested: win.fullAppQuickZapOpen = false
                        onOpenAllChannelsRequested: {
                            win.fullAppQuickZapOpen = false
                            win.openDrawerTab("channels")
                        }
                    }

                    Item {
                        id: rightStatsPanel
                        objectName: "rightStatsPanel"
                        visible: rightPanelContent.statsRendered
                        x: 0
                        y: rightPanelContent.quickZapRendered ? (parent.height - height) : 0
                        width: parent.width
                        height: rightPanelContent.statsPanelH
                        clip: true

                        StatsOverlay {
                            id: dockedStats
                            anchors.left: parent.left
                            anchors.right: parent.right
                            docked: true
                            shown: rightStatsPanel.visible
                            onCloseRequested: win.statsOpen = false
                        }
                    }

                    LiquidGlassDrawer {
                        id: glassDrawer
                        visible: rightPanelContent.drawerRendered
                        x: 0
                        y: rightPanelContent.statsPanelH
                        width: parent.width
                        height: Math.max(0, parent.height - rightPanelContent.statsPanelH)
                        docked: true
                        panelScrolls: rightPanelContent.interactive
                        viewportBottom: rightPanelContent.contentY + rightPanelContent.height - y
                        bottomDocked: middleSplit.portraitStack
                        backdropSource: null
                        open: win.fullAppChromeActive && win.rightDrawerOpen
                        activeTab: win.rightDrawerTab
                        pinned: win.drawerPinned
                        onCloseRequested: {
                            win.drawerPinned = false
                            win.rightDrawerOpen = false
                        }
                        onTogglePinRequested: win.drawerPinned = !win.drawerPinned
                        onTabSelected: function(tabId) {
                            if (tabId === "bezz")
                                bezz.ensureAgentReady()
                            win.rightDrawerTab = tabId
                            win.rightDrawerOpen = true
                        }
                        onOpenShareVideoRequested: { win.ensureExpandedShell(); shareVideoSheet.open() }
                        onOpenUploadVaultVideoRequested: function(filePath) {
                            win.ensureExpandedShell()
                            uploader.reset()
                            shareVideoSheet.open()
                            uploader.selectVideoFile(filePath)
                        }
                        onOpenPlaylistEditorRequested: function(channelId) {
                            win.ensureExpandedShell()
                            if (backend.openPlaylistEditor(channelId))
                                playlistEditorSheet.open()
                        }
                        onOpenSharePlaylistRequested: function(channelId) {
                            win.ensureExpandedShell()
                            sharePlaylistSheet.openForChannel(channelId)
                        }
                        onOpenAddPlaylistRequested: { win.ensureExpandedShell(); addSheet.open() }
                        onOpenConsentRequested: { win.ensureExpandedShell(); bezzConsentSheet.open() }
                        onOpenEnrollRequested: { win.ensureExpandedShell(); enrollSheet.open() }
                    }

                    Rectangle {
                        visible: rightPanelContent.statsRendered && !rightPanelContent.drawerRendered && !rightPanelContent.quickZapRendered
                        x: 0
                        y: rightPanelContent.statsPanelH
                        width: parent.width
                        height: Math.max(0, parent.height - rightPanelContent.statsPanelH)
                        color: theme.panelBg
                        Rectangle {
                            anchors.left: parent.left
                            anchors.top: parent.top
                            anchors.bottom: parent.bottom
                            width: 1
                            color: theme.hairline
                            visible: !middleSplit.portraitStack
                        }
                        Rectangle {
                            anchors.left: parent.left
                            anchors.right: parent.right
                            anchors.top: parent.top
                            height: 1
                            color: theme.hairline
                            visible: middleSplit.portraitStack
                        }
                    }
                }
            }
        }

        BottomControlDock {
            id: bottomControlDock
            objectName: "bottomControlDock"
            anchors.bottom: parent.bottom
            anchors.left: parent.left
            anchors.right: parent.right
            height: animatedHeight
            active: win.fullAppChromeActive
            isPlaying: stage.isPlaying
            subtitleCount: stage.subtitleCount
            activeSubtitleIndex: stage.activeSubtitleIndex
            statsOpen: win.statsOpen
            isCastActive: castManager.casting
            onTogglePlayRequested: win.togglePlayPause()
            onPreviousRequested: {
                if (backend.currentIsSmart)
                    backend.previousSmartTrack()
                else
                    backend.previousChannel()
            }
            onNextRequested: {
                if (backend.currentIsSmart)
                    backend.skipSmartTrack()
                else
                    backend.nextChannel()
            }
            onSeekToMsRequested: function(posMs) { stage.seekToMsSignal(posMs) }
            onToggleSubtitlesRequested: stage.toggleSubtitlesSignal()
            onToggleStatsRequested: win.statsOpen = !win.statsOpen
            onOpenExplorerRequested: win.openDrawerTab("explorer")
            onOpenCastRequested: { win.ensureExpandedShell(); castSheet.open() }
            onToggleCompactRequested: win.toggleCompactShell()
            onToggleFullscreenRequested: win.toggleFullscreen()
        }
    }

    // Minimal & Fullscreen Overlay (strictly active ONLY in minimalPresentation && !modalOpen)
    MinimalStageOverlay {
        id: minimalStageOverlay
        objectName: "minimalStageOverlay"
        anchors.fill: parent
        z: 20
        active: win.minimalPresentation && !win.modalOpen
        minimalMode: win.minimalMode
        fullscreenMode: win.isFullscreen
        menuOpen: win.minimalQuickZapOpen
        menuOpenedByHover: win._minimalQuickZapByHover
        statsOpen: win.statsOpen
        isPlaying: stage.isPlaying
        isBuffering: stage.isBuffering
        backdropSource: stage
        zapOsdVisible: win.zapOsdVisible
        volOsdVisible: win.volOsdVisible
        seekOsdVisible: win.seekOsdVisible
        seekOsdText: win.seekOsdText
        rightToLeft: win.rightToLeft
        onTogglePlayRequested: win.togglePlayPause()
        onToggleExpandRequested: win.toggleMinimalMode()
        onToggleFullscreenRequested: win.toggleFullscreen()
        onMenuOpenChangedRequested: function(isOpen, byHover) {
            win.minimalQuickZapOpen = isOpen
            win._minimalQuickZapByHover = byHover
        }
    }

    // 6b. Floating non-blocking status toasts (parented to Overlay.overlay so toasts appear above open sheets!).
    ToastOverlay {
        id: toastOverlay
        objectName: "toastOverlay"
        parent: Basic.Overlay.overlay
        z: 1000
        anchors.top: parent ? parent.top : undefined
        anchors.horizontalCenter: parent ? parent.horizontalCenter : undefined
        anchors.topMargin: win.fullAppChromeActive ? 4 : 18
        compact: win.fullAppChromeActive
        maxHeight: win.fullAppChromeActive ? Math.max(24, Math.min(38, topChromeBar.expandedHeight - 8)) : 0
        message: backend.toastText
        kind: backend.toastKind
        sequence: backend.toastSeq
    }

    // 7. Command Palette (Ctrl+K).
    CommandPalette {
        id: commandPalette
        objectName: "commandPalette"
        rightToLeft: win.rightToLeft
        onExecuteAction: function(actionId, payload) { win.runPaletteAction(actionId, payload) }
    }

    // 7b. Bezz OS Agent Permission Grant & Agents/Trust Sheet.
    BezzConsentSheet {
        id: bezzConsentSheet
        objectName: "bezzConsentSheet"
        rightToLeft: win.rightToLeft
    }

    // 7b2. Non-spoofable Single-Surface ActionGate ExceptionGateSheet (trusted UI only, 400ms arming).
    Rectangle {
        id: exceptionGateOverlay
        objectName: "exceptionGateOverlay"
        parent: Basic.Overlay.overlay
        x: 0
        y: 0
        width: win.width
        height: win.height
        z: 950
        visible: bezz.hasPendingExceptionGate
        color: theme.light ? "#58000000" : "#98000000"

        onVisibleChanged: {
            if (visible) {
                Qt.callLater(function() { exceptionGateSheet.forceActiveFocus() })
            }
        }

        MouseArea {
            anchors.fill: parent
        }

        KitUI.ExceptionGateSheet {
            id: exceptionGateSheet
            objectName: "exceptionGateSheet"
            anchors.centerIn: parent
            width: Math.min(448, Math.max(300, win.width - 28))
            visible: exceptionGateOverlay.visible
            title: bezz.pendingExceptionGate.title || qsTr("Confirm Security Exception")
            reason: bezz.pendingExceptionGate.reason || qsTr("Explicit operator approval is required to proceed.")
            proposalId: bezz.pendingExceptionGate.challengeId || ""
            nonce: bezz.pendingExceptionGate.nonce || ""
            riskClass: bezz.pendingExceptionGate.riskClass || "destructive"
            gateTier: bezz.pendingExceptionGate.gateTier || "exception_gate"
            originApp: bezz.pendingExceptionGate.originApp || ""
            targetApp: bezz.pendingExceptionGate.targetApp || ""
            maxOps: Number(bezz.pendingExceptionGate.maxOps || 0)
            ttlSec: Number(bezz.pendingExceptionGate.ttlSec || 0)
            targetContext: bezz.pendingExceptionGate.contextId || "personal"
            scopeText: bezz.pendingExceptionGate.scope || ""
            digestShort: bezz.pendingExceptionGate.digestShort || ""
            errorMessage: bezz.pendingExceptionGate.error || ""
            busy: bezz.pendingExceptionGateBusy
            onApproved: function(proposalId, nonce, authMethod) {
                bezz.approveExceptionGate(proposalId, nonce, authMethod)
            }
            onDenied: function(proposalId, nonce) {
                bezz.denyExceptionGate(proposalId, nonce)
            }
            onCancelRequested: bezz.cancelExceptionGate(exceptionGateSheet.proposalId)
            onMinimizeRequested: bezz.cancelExceptionGate(exceptionGateSheet.proposalId)
        }
    }

    // 7b3. Benign Form / URL InlineElicitation Overlay (strictly separated from ExceptionGateSheet).
    Rectangle {
        id: inlineElicitationOverlay
        objectName: "inlineElicitationOverlay"
        parent: Basic.Overlay.overlay
        x: 0
        y: 0
        width: win.width
        height: win.height
        z: 940
        visible: !bezz.hasPendingExceptionGate && bezz.hasPendingElicitation
        color: theme.light ? "#48000000" : "#78000000"

        MouseArea {
            anchors.fill: parent
        }

        KitUI.InlineElicitation {
            id: inlineElicitationSheet
            objectName: "inlineElicitationSheet"
            anchors.centerIn: parent
            width: Math.min(416, Math.max(300, win.width - 28))
            visible: inlineElicitationOverlay.visible
            elicitationId: bezz.pendingElicitation.elicitationId || ""
            mode: bezz.pendingElicitation.mode || "form"
            title: bezz.pendingElicitation.title || qsTr("Agent Input Requested")
            message: bezz.pendingElicitation.message || ""
            requestedSchema: bezz.pendingElicitation.requestedSchema || ({})
            url: bezz.pendingElicitation.url || ""
            busy: bezz.pendingElicitationBusy
            onResponded: function(elicitationId, action, content) {
                bezz.respondElicitation(elicitationId, action, content)
            }
            onOpenUrlRequested: function(url) {
                backend.openExternalEcosystemUrl(url)
            }
        }
    }

    // 7c. Playlist Studio Editor Sheet (double-click any Smart Playlist or press E).
    PlaylistEditorSheet {
        id: playlistEditorSheet
        rightToLeft: win.rightToLeft
        onShareRequested: function(channelId) {
            sharePlaylistSheet.openForChannel(channelId)
        }
    }

    // 7d. Ecosystem Share & Export Sheet.
    SharePlaylistSheet {
        id: sharePlaylistSheet
        rightToLeft: win.rightToLeft
        onEnrollRequested: enrollSheet.open()
    }

    // 7e. Safe Import Preview Sheet (omarchytv:// links, .omarchytv.json, .m3u8 drops).
    ImportPlaylistSheet {
        id: importPlaylistSheet
        rightToLeft: win.rightToLeft
    }

    // 7f. Sentinel One-Time Email & Ed25519 Machine Enrollment Sheet.
    EnrollSheet {
        id: enrollSheet
        rightToLeft: win.rightToLeft
    }

    // 7g. Multi-Protocol LAN Cast & QR Second-Screen Sheet (C).
    CastSheet {
        id: castSheet
        rightToLeft: win.rightToLeft
    }

    // 7h. "Have a video to share?" Native OCME Creator Upload & Split Sheet Studio (U).
    ShareVideoSheet {
        id: shareVideoSheet
        rightToLeft: win.rightToLeft
        onOpenEnrollRequested: {
            shareVideoSheet.close()
            enrollSheet.open()
        }
    }

    Connections {
        target: backend
        function onEnrollmentRequired() {
            win.ensureExpandedShell()
            enrollSheet.open()
        }
        function onEnrollmentRequiredForSharing() {
            win.ensureExpandedShell()
            enrollSheet.open()
        }
    }

    // Global external file DropArea (.m3u8, .omarchytv.json, video files).
    DropArea {
        id: externalDropArea
        anchors.fill: parent
        z: 100
        onEntered: function(drag) {
            if (drag.hasUrls)
                drag.accept(Qt.CopyAction)
            else
                drag.accepted = false
        }
        onDropped: function(drop) {
            if (drop.hasUrls && drop.urls.length > 0) {
                backend.previewImportFromString(drop.urls[0].toString())
                drop.accept()
            }
        }

        Rectangle {
            anchors.fill: parent
            anchors.margins: 18
            visible: externalDropArea.containsDrag
            radius: theme.cardRadius > 0 ? theme.cardRadius : 16
            color: theme.glassFillStrong
            border.width: 2
            border.color: theme.accent

            ColumnLayout {
                anchors.centerIn: parent
                spacing: Tokens.spaceSm

                Icon {
                    Layout.alignment: Qt.AlignHCenter
                    name: "upload"
                    size: 32
                    color: theme.accent
                }

                Text {
                    Layout.alignment: Qt.AlignHCenter
                    text: qsTr("Drop playlist or media file to import")
                    font.family: Tokens.sansFamily
                    font.pixelSize: Tokens.fontTitle
                    font.weight: Font.Bold
                    color: theme.foreground
                }

                Text {
                    Layout.alignment: Qt.AlignHCenter
                    text: qsTr("Supports .aimvc.json, .m3u8, .m3u, and local video files")
                    font.family: Tokens.sansFamily
                    font.pixelSize: Tokens.fontBodySmall
                    color: theme.mutedText
                }
            }
        }
    }

    // 8. Add M3U Playlist / Import Share Link ModalSheet (A).
    ModalSheet {
        id: addSheet
        objectName: "addDialog"
        title: qsTr("Add playlist or share link")
        subtitle: qsTr("Paste an omarchy-rocks:// or aimvc:// share link, HTTP(S) M3U URL, or local .m3u8 / .json path")
        iconName: "plus"
        sheetWidth: 500
        rightToLeft: win.rightToLeft
        onOpened: {
            m3uInput.text = ""
            m3uInput.focusInput()
        }

        function submitAddOrImport() {
            const val = m3uInput.text.trim()
            if (val.length === 0)
                return
            addSheet.close()
            const lowerVal = val.toLowerCase()
            if (lowerVal.startsWith("omarchy-rocks://") || lowerVal.startsWith("omarchyrocks://") || lowerVal.startsWith("omarchytv://") || lowerVal.startsWith("aimvc://") || lowerVal.endsWith(".json")) {
                backend.previewImportFromString(val)
            } else {
                backend.addM3uPlaylist(val)
            }
        }

        SearchField {
            id: m3uInput
            Layout.fillWidth: true
            iconName: "radio"
            placeholderText: qsTr("aimvc://playlist?... or https://example.com/channels.m3u8")
            onAccepted: addSheet.submitAddOrImport()
        }

        RowLayout {
            Layout.fillWidth: true
            Layout.topMargin: Tokens.spaceSm
            spacing: Tokens.spaceSm

            Item { Layout.fillWidth: true }

            ActionButton {
                variant: "ghost"
                text: qsTr("Cancel")
                onClicked: addSheet.close()
            }

            ActionButton {
                variant: "primary"
                iconName: "plus"
                text: qsTr("Add playlist")
                enabled: m3uInput.text.trim().length > 0
                onClicked: addSheet.submitAddOrImport()
            }
        }
    }

    // 9. Channel Settings ModalSheet (S).
    ModalSheet {
        id: settingsSheet
        objectName: "settingsDialog"
        title: qsTr("Channel settings")
        subtitle: qsTr("Playback preferences, open-stream connectors, and broadcaster origin")
        iconName: "settings"
        sheetWidth: 520
        rightToLeft: win.rightToLeft
        onOpened: originInput.text = backend.mvcOrigin
        onClosed: {
            if (originInput.text !== backend.mvcOrigin)
                backend.mvcOrigin = originInput.text
        }

        // Sentinel Account & Device Enrollment status card
        Rectangle {
            Layout.fillWidth: true
            implicitHeight: enrollRow.implicitHeight + 20
            radius: theme.controlRadius > 0 ? theme.controlRadius : 8
            color: theme.surface1
            border.width: 1
            border.color: backend.enrolled ? theme.accentGlow : theme.hairline

            GridLayout {
                id: enrollRow
                anchors.fill: parent
                anchors.margins: 10
                columns: settingsSheet.width < 460 ? 1 : 2
                columnSpacing: Tokens.spaceSm
                rowSpacing: Tokens.spaceSm

                ColumnLayout {
                    Layout.fillWidth: true
                    spacing: 2

                    Text {
                        Layout.fillWidth: true
                        text: backend.enrolled ? qsTr("AI Music Video Channel & OCME Pass active") : qsTr("AI Music Video Channel & OCME Pass (Optional)")
                        font.family: Tokens.sansFamily
                        font.pixelSize: Tokens.fontBodySmall
                        font.weight: Font.DemiBold
                        color: theme.foreground
                    }

                    Text {
                        Layout.fillWidth: true
                        text: backend.enrolled
                              ? (backend.enrolledCreatorDid.length > 0
                                 ? backend.enrolledEmail + " · " + backend.enrolledCreatorDid
                                 : backend.enrolledEmail)
                              : qsTr("Optional — only needed for the 24/7 AI Music Video Channel broadcast & OCME uploads. Bezz, playlists, and open streams never require an account.")
                        font.family: backend.enrolled ? Tokens.monoFamily : Tokens.sansFamily
                        font.pixelSize: Tokens.fontCaption
                        color: backend.enrolled ? theme.accent : theme.mutedText
                        wrapMode: Text.Wrap
                        elide: Text.ElideRight
                    }
                }

                ActionButton {
                    variant: backend.enrolled ? "ghost" : "primary"
                    iconName: backend.enrolled ? "close" : "shield"
                    text: backend.enrolled ? qsTr("Unlink device") : qsTr("Verify email")
                    implicitHeight: 32
                    onClicked: {
                        if (backend.enrolled) {
                            backend.unlinkDevice()
                        } else {
                            settingsSheet.close()
                            enrollSheet.open()
                        }
                    }
                }
            }
        }

        ToggleRow {
            objectName: "mvcToggle"
            Layout.fillWidth: true
            title: qsTr("Enable The AI Music Video Channel")
            description: qsTr("24/7 live HLS channel via Sentinel-verified partner stream")
            checked: backend.musicVideoChannelEnabled
            onToggled: function(val) { backend.musicVideoChannelEnabled = val }
        }

        // Visual Skin Picker (AIMVC Lunar, Solunaria, + user drop-in skins)
        ColumnLayout {
            Layout.fillWidth: true
            spacing: Tokens.spaceSm

            RowLayout {
                Layout.fillWidth: true
                spacing: Tokens.spaceSm

                ColumnLayout {
                    Layout.fillWidth: true
                    spacing: 2

                    Text {
                        text: qsTr("Visual skin")
                        font.family: Tokens.sansFamily
                        font.pixelSize: Tokens.fontBody
                        font.weight: Font.Medium
                        color: theme.foreground
                    }

                    Text {
                        text: qsTr("Switches backdrop, brand crest, icons, fractal geometry, and Bezz bumpers")
                        font.family: Tokens.sansFamily
                        font.pixelSize: Tokens.fontCaption
                        color: theme.mutedText
                        wrapMode: Text.Wrap
                        Layout.fillWidth: true
                    }
                }

                ActionButton {
                    variant: "ghost"
                    iconName: "refresh"
                    text: qsTr("Reload skins")
                    implicitHeight: 28
                    onClicked: {
                        skin.reload()
                        backend.showToast(qsTr("Reloaded skins"))
                    }
                }
            }

            ColumnLayout {
                Layout.fillWidth: true
                spacing: 6

                Repeater {
                    model: skin.availableSkins

                    delegate: Rectangle {
                        required property var modelData
                        readonly property bool isCurrent: modelData.id === skin.activeSkinId

                        Layout.fillWidth: true
                        implicitHeight: skinRow.implicitHeight + 16
                        radius: theme.controlRadius
                        color: isCurrent
                               ? Qt.rgba(theme.accent.r, theme.accent.g, theme.accent.b, 0.16)
                               : (skinCardMouse.containsMouse ? theme.surfaceRaised : theme.surface1)
                        border.width: isCurrent ? 1.5 : 1
                        border.color: isCurrent ? theme.accent : theme.hairline

                        RowLayout {
                            id: skinRow
                            anchors.fill: parent
                            anchors.margins: 8
                            spacing: Tokens.spaceSm

                            // 3-dot palette preview swatch
                            Rectangle {
                                implicitWidth: 44
                                implicitHeight: 28
                                radius: 7
                                color: modelData.background || "#090a10"
                                border.width: 1
                                border.color: Qt.rgba(1, 1, 1, 0.16)

                                Row {
                                    anchors.centerIn: parent
                                    spacing: 4

                                    Rectangle {
                                        width: 10
                                        height: 10
                                        radius: 5
                                        color: modelData.accent || "#818cf8"
                                    }

                                    Rectangle {
                                        width: 10
                                        height: 10
                                        radius: 5
                                        color: modelData.secondary || "#38bdf8"
                                    }
                                }
                            }

                            ColumnLayout {
                                Layout.fillWidth: true
                                spacing: 1

                                Text {
                                    text: modelData.name || modelData.id
                                    font.family: Tokens.sansFamily
                                    font.pixelSize: Tokens.fontBody
                                    font.weight: isCurrent ? Font.DemiBold : Font.Medium
                                    color: theme.foreground
                                    elide: Text.ElideRight
                                    Layout.fillWidth: true
                                }

                                Text {
                                    visible: (modelData.subtitle || "").length > 0
                                    text: modelData.subtitle || ""
                                    font.family: Tokens.sansFamily
                                    font.pixelSize: Tokens.fontCaption
                                    color: theme.mutedText
                                    elide: Text.ElideRight
                                    Layout.fillWidth: true
                                }
                            }

                            PillBadge {
                                visible: isCurrent
                                text: qsTr("ACTIVE")
                                variant: "accent"
                            }
                        }

                        MouseArea {
                            id: skinCardMouse
                            anchors.fill: parent
                            hoverEnabled: true
                            cursorShape: Qt.PointingHandCursor
                            onClicked: {
                                if (skin.setActiveSkinId(modelData.id)) {
                                    backend.showToast(qsTr("Skin: %1").arg(skin.activeSkinName), "success")
                                    win.playThemeDefault()
                                }
                            }
                        }
                    }
                }
            }
        }

        ToggleRow {
            Layout.fillWidth: true
            title: qsTr("Use active skin palette")
            description: qsTr("Use the selected skin's colors (turn off to follow your Omarchy desktop theme)")
            checked: backend.aimvcBrandTheme
            onToggled: function(val) { backend.aimvcBrandTheme = val }
        }

        ToggleRow {
            Layout.fillWidth: true
            title: qsTr("Auto-play default video on launch")
            description: qsTr("Start the featured DHH × Lex Fridman episode automatically when opening Omarchy Rocks")
            checked: backend.autoTuneOnLaunch
            onToggled: function(val) { backend.autoTuneOnLaunch = val }
        }

        // Player Audio Pathway (clear separation from Omarchy system master volume)
        GridLayout {
            Layout.fillWidth: true
            columns: settingsSheet.width < 480 ? 1 : 2
            columnSpacing: Tokens.spaceSm
            rowSpacing: Tokens.spaceSm

            ColumnLayout {
                Layout.fillWidth: true
                spacing: 2

                Text {
                    text: qsTr("Player volume (app gain)")
                    font.family: Tokens.sansFamily
                    font.pixelSize: Tokens.fontBody
                    font.weight: Font.Medium
                    color: theme.foreground
                }

                Text {
                    text: qsTr("Independent of Omarchy system volume · keep at 100% to control loudness purely with system keys")
                    font.family: Tokens.sansFamily
                    font.pixelSize: Tokens.fontCaption
                    color: theme.mutedText
                    wrapMode: Text.Wrap
                    Layout.fillWidth: true
                }
            }

            RowLayout {
                spacing: Tokens.spaceSm
                Layout.alignment: settingsSheet.width < 480 ? Qt.AlignLeft : Qt.AlignVCenter

                VolumeControl {
                    compact: false
                    showSlider: true
                    sliderWidth: 86
                    volume: backend.volume
                    muted: backend.muted
                    onVolumeEdited: function(v) {
                        if (backend.muted && v > 0.01)
                            backend.muted = false
                        backend.volume = v
                    }
                    onMuteToggled: backend.muted = !backend.muted
                    onUnityResetRequested: backend.resetVolumeUnity()
                    onWheelAdjusted: function(delta) { backend.adjustVolume(delta) }
                }

                ActionButton {
                    visible: backend.muted || backend.volume < 0.99
                    variant: "ghost"
                    text: qsTr("100%")
                    implicitHeight: 28
                    leftPadding: 8
                    rightPadding: 8
                    onClicked: backend.resetVolumeUnity()
                }
            }
        }

        ToggleRow {
            Layout.fillWidth: true
            title: qsTr("Scroll over video adjusts player volume")
            description: qsTr("Two-finger drag or mouse wheel inside the video player changes app-only gain (turn off to avoid accidental dips)")
            checked: backend.wheelVolumeEnabled
            onToggled: function(val) { backend.wheelVolumeEnabled = val }
        }

        // Interface scale stepper (Ctrl++ / Ctrl+- / Ctrl+0) — stacks cleanly on narrow tiles
        GridLayout {
            Layout.fillWidth: true
            columns: settingsSheet.width < 480 ? 1 : 2
            columnSpacing: Tokens.spaceSm
            rowSpacing: Tokens.spaceSm

            ColumnLayout {
                Layout.fillWidth: true
                spacing: 2

                Text {
                    text: qsTr("Interface scale")
                    font.family: Tokens.sansFamily
                    font.pixelSize: Tokens.fontBody
                    font.weight: Font.Medium
                    color: theme.foreground
                }

                Text {
                    text: qsTr("Scales typography & controls for 4K TVs or compact tiles (Ctrl++ / Ctrl+- / Ctrl+0)")
                    font.family: Tokens.sansFamily
                    font.pixelSize: Tokens.fontCaption
                    color: theme.mutedText
                    wrapMode: Text.Wrap
                    Layout.fillWidth: true
                }
            }

            RowLayout {
                spacing: Tokens.spaceSm
                Layout.alignment: settingsSheet.width < 480 ? Qt.AlignLeft : Qt.AlignVCenter

                ActionButton {
                    variant: "subtle"
                    text: "−"
                    implicitHeight: 30
                    leftPadding: 10
                    rightPadding: 10
                    onClicked: backend.zoomOut()
                }

                Text {
                    Layout.preferredWidth: 44
                    horizontalAlignment: Text.AlignHCenter
                    text: Math.round(backend.uiZoom * 100) + "%"
                    font.family: Tokens.monoFamily
                    font.pixelSize: Tokens.fontBodySmall
                    font.weight: Font.DemiBold
                    color: theme.foreground
                }

                ActionButton {
                    variant: "subtle"
                    text: "+"
                    implicitHeight: 30
                    leftPadding: 10
                    rightPadding: 10
                    onClicked: backend.zoomIn()
                }

                ActionButton {
                    visible: Math.abs(backend.uiZoom - 1.0) > 0.01
                    variant: "ghost"
                    text: qsTr("Reset")
                    implicitHeight: 30
                    leftPadding: 8
                    rightPadding: 8
                    onClicked: backend.resetZoom()
                }
            }
        }

        ToggleRow {
            Layout.fillWidth: true
            title: qsTr("Ambient cinema glow")
            description: qsTr("Softly bleed video edge colors into the canvas backdrop")
            checked: backend.ambientMode
            onToggled: function(val) { backend.ambientMode = val }
        }

        ToggleRow {
            Layout.fillWidth: true
            title: qsTr("Auto-hide playback controls")
            description: qsTr("Fade floating HUD and cursor away after inactivity")
            checked: backend.autoHideHud
            onToggled: function(val) { backend.autoHideHud = val }
        }

        Rectangle {
            Layout.fillWidth: true
            implicitHeight: 1
            color: theme.hairline
        }

        // Bezz OS Agent configuration card (harness, model, driving mode, permissions)
        Rectangle {
            Layout.fillWidth: true
            implicitHeight: bezzCfgRow.implicitHeight + 18
            radius: theme.controlRadius > 0 ? theme.controlRadius : 8
            color: theme.surface1
            border.width: 1
            border.color: bezz.consentGranted ? theme.accentGlow : theme.hairline

            RowLayout {
                id: bezzCfgRow
                anchors.fill: parent
                anchors.margins: 9
                spacing: Tokens.spaceSm

                ColumnLayout {
                    Layout.fillWidth: true
                    spacing: 2

                    Text {
                        text: qsTr("Bezz OS Agent permissions")
                        font.family: Tokens.sansFamily
                        font.pixelSize: Tokens.fontBody
                        font.weight: Font.Medium
                        color: theme.foreground
                    }

                    Text {
                        Layout.fillWidth: true
                        text: bezz.effectiveHarnessBadge + " · " + bezz.drivingMode
                        font.family: Tokens.monoFamily
                        font.pixelSize: Tokens.fontCaption
                        color: theme.mutedText
                        elide: Text.ElideRight
                    }
                }

                ActionButton {
                    variant: bezz.consentGranted ? "subtle" : "primary"
                    iconName: "shield"
                    text: bezz.consentGranted ? qsTr("Update Grant") : qsTr("Connect Agent")
                    implicitHeight: 30
                    leftPadding: 10
                    rightPadding: 10
                    onClicked: {
                        settingsSheet.close()
                        bezzConsentSheet.open()
                    }
                }
            }
        }

        Text {
            text: qsTr("Open-stream connectors (Bezz discovery)")
            font.family: Tokens.sansFamily
            font.pixelSize: Tokens.fontBodySmall
            font.weight: Font.DemiBold
            color: theme.secondaryText
        }

        ToggleRow {
            Layout.fillWidth: true
            title: qsTr("YouTube (yt-dlp + Atom RSS)")
            description: qsTr("Search YouTube and resolve fresh playback URLs just-in-time")
            checked: bezz.youtubeEnabled
            onToggled: function(val) { bezz.youtubeEnabled = val }
        }

        ToggleRow {
            Layout.fillWidth: true
            title: qsTr("PeerTube / SepiaSearch (Fediverse)")
            description: qsTr("Keyless federated search streaming direct HLS master.m3u8")
            checked: bezz.peertubeEnabled
            onToggled: function(val) { bezz.peertubeEnabled = val }
        }

        ToggleRow {
            Layout.fillWidth: true
            title: qsTr("Internet Archive (archive.org)")
            description: qsTr("Public-domain cinema, sci-fi, concerts, and archival collections")
            checked: bezz.archiveEnabled
            onToggled: function(val) { bezz.archiveEnabled = val }
        }

        ToggleRow {
            Layout.fillWidth: true
            title: qsTr("NASA Image & Video Library")
            description: qsTr("Public-domain 1080p/4K spacewalks, launches, and Earth views")
            checked: bezz.nasaEnabled
            onToggled: function(val) { bezz.nasaEnabled = val }
        }

        ToggleRow {
            Layout.fillWidth: true
            title: qsTr("media.ccc.de (Open Tech Talks)")
            description: qsTr("Keyless Linux, security, and Chaos Communication Congress talks")
            checked: bezz.cccEnabled
            onToggled: function(val) { bezz.cccEnabled = val }
        }

        ToggleRow {
            Layout.fillWidth: true
            title: qsTr("iptv-org (Legal Free-to-Air Live TV)")
            description: qsTr("Locally cached directory of public legal live HLS broadcasts")
            checked: bezz.iptvOrgEnabled
            onToggled: function(val) { bezz.iptvOrgEnabled = val }
        }

        ToggleRow {
            Layout.fillWidth: true
            title: qsTr("Local media library (~/Videos)")
            description: qsTr("Allow Bezz to include local video files from your home folder")
            checked: bezz.localMediaEnabled
            onToggled: function(val) { bezz.localMediaEnabled = val }
        }

        ActionButton {
            variant: "subtle"
            iconName: "refresh"
            text: qsTr("Sync local studio playlists")
            onClicked: backend.syncLocalStudioPlaylists(false)
        }

        Rectangle {
            Layout.fillWidth: true
            implicitHeight: 1
            color: theme.hairline
        }

        ColumnLayout {
            Layout.fillWidth: true
            spacing: 6

            Text {
                text: qsTr("Session origin override")
                font.family: Tokens.sansFamily
                font.pixelSize: Tokens.fontBodySmall
                font.weight: Font.Medium
                color: theme.secondaryText
            }

            SearchField {
                id: originInput
                Layout.fillWidth: true
                iconName: "radio"
                placeholderText: "https://www.musicvideochannel.ai"
                onEditingFinished: backend.mvcOrigin = text
                onAccepted: backend.mvcOrigin = text
            }
        }

        Flow {
            Layout.fillWidth: true
            Layout.topMargin: Tokens.spaceXs
            spacing: Tokens.spaceSm

            ActionButton {
                variant: "primary"
                text: qsTr("Done")
                onClicked: settingsSheet.close()
            }

            ActionButton {
                variant: "subtle"
                iconName: "layers"
                text: qsTr("Restore default playlists")
                onClicked: backend.restoreDefaultSmartChannels()
            }

            ActionButton {
                visible: backend.customPlaylistCount > 0
                variant: "danger"
                iconName: "trash"
                text: qsTr("Clear custom M3U playlists")
                onClicked: backend.clearCustomPlaylists()
            }
        }
    }

    // 10. Keyboard Shortcuts ModalSheet (?).
    ModalSheet {
        id: helpSheet
        objectName: "help"
        title: qsTr("Keyboard shortcuts")
        subtitle: qsTr("Every control is reachable without lifting your hands")
        iconName: "keyboard"
        sheetWidth: 520
        rightToLeft: win.rightToLeft

        GridLayout {
            Layout.fillWidth: true
            columns: helpSheet.width < 460 ? 1 : 2
            columnSpacing: Tokens.spaceLg
            rowSpacing: Tokens.spaceSm

            Repeater {
                model: [
                    { key: "Enter", desc: qsTr("Watch selected channel") },
                    { key: "Space", desc: qsTr("Play or pause") },
                    { key: "↑ / ↓", desc: qsTr("Previous / next channel") },
                    { key: "1–9 / Alt+0", desc: qsTr("Tune OCME CH 01–10") },
                    { key: "← / →", desc: qsTr("Seek VoD ±10s (Shift ±30s)") },
                    { key: "[ / ]", desc: qsTr("VoD playback speed") },
                    { key: "V", desc: qsTr("Toggle closed captions") },
                    { key: "G", desc: qsTr("Toggle channel guide") },
                    { key: "J", desc: qsTr("Ask Bezz AI curator") },
                    { key: "Shift+J", desc: qsTr("Bezz OS Agent permissions") },
                    { key: "Ctrl+K", desc: qsTr("Command palette") },
                    { key: "E", desc: qsTr("Edit smart playlist") },
                    { key: "Ctrl+Z", desc: qsTr("Undo playlist edit") },
                    { key: "Ctrl+±", desc: qsTr("Scale UI zoom") },
                    { key: "Shift+N", desc: qsTr("Next smart track") },
                    { key: "/", desc: qsTr("Filter channels") },
                    { key: "F", desc: qsTr("Toggle fullscreen") },
                    { key: "H", desc: qsTr("Back to Home") },
                    { key: "X", desc: qsTr("Toggle minimal player") },
                    { key: "Z", desc: qsTr("Full-bleed fill / aspect fit") },
                    { key: "P", desc: qsTr("Toggle floating PiP window") },
                    { key: "B", desc: qsTr("Toggle ambient glow") },
                    { key: "I", desc: qsTr("Toggle stream telemetry") },
                    { key: "M", desc: qsTr("Mute or unmute player") },
                    { key: "- / + / 0", desc: qsTr("Player volume / reset 100%") },
                    { key: "R", desc: qsTr("Reload stream") },
                    { key: "C", desc: qsTr("Cast to TV or screen") },
                    { key: "U", desc: qsTr("Have a video to share? (Upload)") },
                    { key: "Shift+M / 1–3", desc: qsTr("Drop screening marker (note / pass / fix / reject)") },
                    { key: "A / S", desc: qsTr("Add M3U / Settings") },
                    { key: "? / Q", desc: qsTr("Shortcuts / Quit") }
                ]

                RowLayout {
                    required property var modelData
                    Layout.fillWidth: true
                    spacing: Tokens.spaceSm

                    Rectangle {
                        implicitWidth: Math.max(54, kText.implicitWidth + 14)
                        implicitHeight: 24
                        radius: 5
                        color: theme.surface2
                        border.width: 1
                        border.color: theme.hairline

                        Text {
                            id: kText
                            anchors.centerIn: parent
                            text: modelData.key
                            font.family: Tokens.monoFamily
                            font.pixelSize: 11
                            font.weight: Font.Medium
                            color: theme.accent
                        }
                    }

                    Text {
                        Layout.fillWidth: true
                        text: modelData.desc
                        font.family: Tokens.sansFamily
                        font.pixelSize: Tokens.fontBodySmall
                        color: theme.secondaryText
                        elide: Text.ElideRight
                    }
                }
            }
        }
    }
}
