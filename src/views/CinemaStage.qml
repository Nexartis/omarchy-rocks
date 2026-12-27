import QtQuick
import QtQuick.Controls.Basic as Basic
import QtQuick.Effects
import QtQuick.Layouts
import QtMultimedia
import OmarchyUI

// Unified Single-Home-Page Cinema Stage:
// - Consistent full-bleed Moon Astronaut & AI Flag background over the living
//   GPU Mandelbrot swirl at ALL times.
// - Starting any channel plays immediately in the floating Lunar Cinema Player
//   floating above the Astronaut (angled toward the visor on wide screens).
// - "Minimize UI" collapses the outer desktop shell down to JUST the floating
//   player at its exact desktop pixel coordinates; dragging it anywhere and
//   expanding blooms the full app shell back around its current desktop spot!
Item {
    id: root

    property bool rightToLeft: false
    property bool compactShell: false
    property bool fullscreenMode: false
    property bool minimalMode: false
    property bool fullAppChromeActive: true
    property bool ambientHomeActive: false
    property bool tiledSideOpen: false
    property bool tiledBottomOpen: false
    property bool isPlaying: false
    property bool isBuffering: false
    property bool prolongedBuffering: false
    property bool mainVideoReady: false
    property bool prerollKeepAlive: false
    property int subtitleCount: 0
    property int activeSubtitleIndex: -1
    readonly property Item activeVideoFrame: videoFrame

    readonly property bool showPrerollLoop: backend.playbackRequested
                                            && backend.currentPrerollUrl.toString().length > 0
                                            && (!root.mainVideoReady || backend.loading || root.prolongedBuffering || backend.errorText.length > 0)

    onIsBufferingChanged: {
        backend.buffering = isBuffering
        if (isBuffering && mainVideoReady) {
            prolongedBufferTimer.restart()
        } else {
            prolongedBufferTimer.stop()
            prolongedBuffering = false
        }
    }
    onMainVideoReadyChanged: backend.mainVideoReady = mainVideoReady
    onShowPrerollLoopChanged: {
        if (showPrerollLoop) {
            prerollReleaseTimer.stop()
            prerollKeepAlive = true
        } else {
            prerollReleaseTimer.restart()
        }
    }
    Component.onCompleted: {
        prerollKeepAlive = showPrerollLoop
        _ready = true
    }

    Connections {
        target: backend
        function onStreamChanged() {
            if (!backend.playbackRequested) {
                prerollReleaseTimer.stop()
                prolongedBufferTimer.stop()
                root.prolongedBuffering = false
                root.prerollKeepAlive = false
            }
        }
    }

    Timer {
        id: prolongedBufferTimer
        interval: 2500
        repeat: false
        onTriggered: {
            if (root.isBuffering && root.mainVideoReady)
                root.prolongedBuffering = true
        }
    }

    // Release the secondary preroll MediaPlayer cleanly after its fade-out completes so
    // hardware video decoders (e.g. VA-API / V4L2 Request API) stay 100% dedicated to live playback.
    Timer {
        id: prerollReleaseTimer
        interval: 450
        repeat: false
        onTriggered: {
            if (!root.showPrerollLoop)
                root.prerollKeepAlive = false
        }
    }

    signal watchFirstRequested()
    signal toggleCompactShellRequested()
    signal toggleFullscreenRequested()
    signal startDragWindowRequested()
    signal openGuideRequested()
    signal openBezzRequested()
    signal openCastRequested()
    signal openShareVideoRequested()
    signal openCommandPaletteRequested()
    signal openSettingsRequested()
    signal tuneIndexRequested(int index)
    signal editPlaylistRequested(string channelId)
    signal volumeWheelAdjusted()
    signal seekFeedbackRequested(string label)
    signal stageClicked()
    signal stageDoubleClicked()

    // Forwarded to the lazy MediaPlayer inside the Loader.
    signal togglePlayPauseSignal()
    signal playSignal()
    signal pauseSignal()
    signal seekToMsSignal(double posMs)
    signal seekDeltaMsSignal(double deltaMs)
    signal toggleSubtitlesSignal()

    onCompactShellChanged: {
        if (compactShell)
            playerBezel.pulseControls()
    }

    // Pure geometry helper shared by live layout AND desktop-anchored shell expand
    // so the floating player stays locked to the exact same desktop pixels on expand.
    function computeTvRect(w, h, forceFullAppChrome) {
        const fullAppChrome = (forceFullAppChrome === undefined) ? root.fullAppChromeActive : !!forceFullAppChrome
        const safeW = Math.max(120, w)
        const safeH = Math.max(90, h)
        const tight = safeH < 460
        const portrait = safeH > safeW * 1.04 || safeW < 680
        const dockReserve = fullAppChrome
                            ? 16
                            : (tight ? 92 : (portrait ? 216 : 196))
        const topFloor = fullAppChrome ? 16 : 58
        const srcW = Math.max(320, skin.backdropWidth)
        const srcH = Math.max(180, skin.backdropHeight)
        const coverScale = Math.max(safeW / srcW, safeH / srcH)
        const imgW = srcW * coverScale
        const imgH = srcH * coverScale
        const imgBiasX = portrait ? skin.backdropBiasXPortrait : skin.backdropBiasXLandscape
        const imgX = (safeW - imgW) * imgBiasX
        const imgY = (safeH - imgH) * skin.backdropBiasY

        if (!portrait && !tight && safeW >= 820) {
            const leftEdgeX = Math.max(24, imgX + imgW * skin.tvLeftLandmark)
            const rightEdgeX = Math.min(safeW - 24, imgX + imgW * skin.tvRightLandmark)
            const topEdgeY = Math.max(topFloor, imgY + imgH * skin.tvTopLandmark)
            const availW = Math.max(200, rightEdgeX - leftEdgeX)
            const availH = Math.max(112, safeH - topEdgeY - dockReserve)
            const centeredStage = Math.abs(skin.tvPerspectiveAngle) < 0.5
            const tvW = Math.min(availW, availH * (16.0 / 9.0), safeW * (centeredStage ? 0.62 : 0.56))
            const tvH = tvW * (9.0 / 16.0)
            const tvX = centeredStage
                        ? Math.max(16, leftEdgeX + (availW - tvW) * 0.5)
                        : Math.max(16, Math.min(safeW - tvW - 16, rightEdgeX - tvW - 18))
            const tvY = Math.max(topEdgeY + 4,
                                 Math.min(safeH - dockReserve - tvH,
                                          topEdgeY + Math.max(4, (availH - tvH) * (centeredStage ? 0.16 : 0.28))))
            return { x: tvX, y: tvY, width: tvW, height: tvH, angled: !centeredStage }
        }

        const padX = safeW < 300 ? 12 : 20
        const maxTvW = Math.max(96, safeW - padX * 2)
        const maxTvH = Math.max(54, safeH - topFloor - dockReserve)
        const tvW = Math.min(maxTvW, maxTvH * (16.0 / 9.0))
        const tvH = tvW * (9.0 / 16.0)
        const tvX = Math.max(padX, (safeW - tvW) * 0.5)
        const tvY = Math.max(topFloor, Math.min(safeH - dockReserve - tvH, (safeH - dockReserve + topFloor - tvH) * 0.5))
        return { x: tvX, y: tvY, width: tvW, height: tvH, angled: false }
    }

    // Unified Home page is visible whenever Launch Stage is active and we aren't in Minimal, Fullscreen, or Detached PiP.
    readonly property bool showHomeScene: root.ambientHomeActive && !root.minimalMode && !root.fullscreenMode && !root.compactShell
    readonly property bool videoInHome: root.showHomeScene && backend.playbackRequested
    readonly property bool tiledBottomPlayer: false
    readonly property bool inlinePlayerControls: root.compactShell
    readonly property bool playerOnlyFull: root.compactShell || root.fullscreenMode || root.minimalMode || !root.showHomeScene

    property bool _ready: false
    property bool _allowFrameAnim: false
    onAmbientHomeActiveChanged: {
        if (root._ready && !Tokens.reducedMotion && !root.compactShell) {
            _allowFrameAnim = true
            homeMorphTimer.restart()
        }
    }
    onMinimalModeChanged: {
        if (root._ready && !Tokens.reducedMotion && !root.compactShell) {
            _allowFrameAnim = true
            homeMorphTimer.restart()
        }
    }
    Connections {
        target: Tokens
        function onReducedMotionChanged() {
            if (Tokens.reducedMotion) {
                homeMorphTimer.stop()
                root._allowFrameAnim = false
            }
        }
    }
    Timer {
        id: homeMorphTimer
        interval: 320
        repeat: false
        onTriggered: root._allowFrameAnim = false
    }
    readonly property bool portraitLike: height > width * 1.04 || width < 680
    readonly property bool tightTile: height < 460

    // Consistent full-bleed skin backdrop AT ALL TIMES (never shrinks/letterboxes).
    readonly property real bgScale: Math.max(width / Math.max(320, skin.backdropWidth),
                                             height / Math.max(180, skin.backdropHeight))
    readonly property real bgW: Math.max(320, skin.backdropWidth) * bgScale
    readonly property real bgH: Math.max(180, skin.backdropHeight) * bgScale
    readonly property real bgX: (width - bgW) * (portraitLike ? skin.backdropBiasXPortrait : skin.backdropBiasXLandscape)
    readonly property real bgY: (height - bgH) * skin.backdropBiasY

    // Include skin.iconRevision in binding so layout recalculates immediately on skin switch.
    readonly property var tvRect: (skin.iconRevision >= 0) ? computeTvRect(width, height) : computeTvRect(width, height)
    readonly property real tvX: tvRect.x
    readonly property real tvY: tvRect.y
    readonly property real tvW: tvRect.width
    readonly property real tvH: tvRect.height
    readonly property bool tvAngled: tvRect.angled

    function formatClock(ms) {
        const total = Math.max(0, Math.floor(ms / 1000))
        const h = Math.floor(total / 3600)
        const m = Math.floor((total % 3600) / 60)
        const s = total % 60
        const pad = function(n) { return n < 10 ? ("0" + n) : String(n) }
        return h > 0 ? (h + ":" + pad(m) + ":" + pad(s)) : (pad(m) + ":" + pad(s))
    }

    Rectangle {
        anchors.fill: parent
        color: theme.canvas
    }

    // Layer 0 + 1: Full-Screen Living Skin Hero Backdrop with Mouse-Reactive Depth Parallax,
    // GPU Atmosphere Motes, Mandelbrot Night Sky, Waving Flag, and Celestial Observatory!
    Item {
        id: lunarScene
        anchors.fill: parent
        visible: root.showHomeScene || (!backend.playbackRequested && !root.compactShell)
        clip: true

        // Silky mouse-reactive depth parallax (non-blocking Wayland-safe HoverHandler)
        property real normPointerX: 0.0
        property real normPointerY: 0.0
        readonly property real travelX: 11
        readonly property real travelY: 7
        property real parallaxX: backend.ambientMode ? (-normPointerX * travelX) : 0.0
        property real parallaxY: backend.ambientMode ? (-normPointerY * travelY) : 0.0
        property real breathScale: 1.016

        Behavior on parallaxX { SmoothedAnimation { velocity: 120; duration: 360 } }
        Behavior on parallaxY { SmoothedAnimation { velocity: 120; duration: 360 } }

        SequentialAnimation on breathScale {
            running: root.showHomeScene && backend.ambientMode
            loops: Animation.Infinite
            NumberAnimation { to: 1.032; duration: 14000; easing.type: Easing.InOutSine }
            NumberAnimation { to: 1.014; duration: 14000; easing.type: Easing.InOutSine }
        }

        HoverHandler {
            blocking: false
            onPointChanged: {
                if (lunarScene.width > 1 && lunarScene.height > 1) {
                    lunarScene.normPointerX = Math.max(-1.0, Math.min(1.0, (point.position.x / lunarScene.width) * 2.0 - 1.0))
                    lunarScene.normPointerY = Math.max(-1.0, Math.min(1.0, (point.position.y / lunarScene.height) * 2.0 - 1.0))
                }
            }
            onHoveredChanged: {
                if (!hovered) {
                    lunarScene.normPointerX = 0.0
                    lunarScene.normPointerY = 0.0
                }
            }
        }

        Image {
            id: moonHeroImg
            x: root.bgX + lunarScene.parallaxX
            y: root.bgY + lunarScene.parallaxY
            width: root.bgW
            height: root.bgH
            scale: lunarScene.breathScale
            transformOrigin: Item.Center
            source: skin.backdropUrl
            fillMode: Image.Stretch
            asynchronous: true
            smooth: true
            opacity: theme.light ? 0.24 : skin.backdropOpacity
        }

        // Subtle audio-reactive stage wash on MVS & Lunar/Solunaria wings
        Rectangle {
            visible: root.showHomeScene && backend.ambientMode
            anchors.fill: parent
            opacity: 0.14 + (backend.audioMeter.active ? backend.audioMeter.bassLevel * 0.22 : 0.0)
            Behavior on opacity { NumberAnimation { duration: 180 } }
            gradient: Gradient {
                orientation: Gradient.Horizontal
                GradientStop { position: 0.0; color: Qt.rgba(theme.accent.r, theme.accent.g, theme.accent.b, 0.36) }
                GradientStop { position: 0.35; color: "transparent" }
                GradientStop { position: 0.65; color: "transparent" }
                GradientStop { position: 1.0; color: Qt.rgba(skin.secondaryColor.r, skin.secondaryColor.g, skin.secondaryColor.b, 0.32) }
            }
        }

        // GPU-composited drifting atmospheric dust / starlight / gold embers / studio bokeh motes (~0% CPU)
        Item {
            id: atmosphereMotes
            width: parent.width
            height: parent.height
            visible: root.showHomeScene && backend.ambientMode
            x: -lunarScene.parallaxX * 0.65
            y: -lunarScene.parallaxY * 0.65

            Repeater {
                model: 18

                Rectangle {
                    id: mote
                    required property int index
                    readonly property real seedA: ((index * 37 + 13) % 100) / 100.0
                    readonly property real seedB: ((index * 61 + 29) % 100) / 100.0
                    readonly property real moteSize: 2.0 + (index % 4) * 1.4
                    width: moteSize
                    height: moteSize
                    radius: moteSize * 0.5
                    color: (index % 3 === 0) ? skin.secondaryColor : theme.accentBright
                    x: seedA * Math.max(1, atmosphereMotes.width)
                    y: seedB * Math.max(1, atmosphereMotes.height)
                    opacity: 0.08 + (index % 5) * 0.06

                    SequentialAnimation on y {
                        running: atmosphereMotes.visible
                        loops: Animation.Infinite
                        NumberAnimation {
                            to: Math.max(0, mote.seedB * Math.max(1, atmosphereMotes.height) - (26 + (mote.index % 5) * 12))
                            duration: 7000 + (mote.index % 6) * 1900
                            easing.type: Easing.InOutSine
                        }
                        NumberAnimation {
                            to: mote.seedB * Math.max(1, atmosphereMotes.height) + (14 + (mote.index % 4) * 8)
                            duration: 7000 + (mote.index % 6) * 1900
                            easing.type: Easing.InOutSine
                        }
                    }

                    SequentialAnimation on opacity {
                        running: atmosphereMotes.visible
                        loops: Animation.Infinite
                        NumberAnimation { to: 0.38; duration: 2400 + (mote.index % 5) * 700; easing.type: Easing.InOutSine }
                        NumberAnimation { to: 0.06; duration: 2400 + (mote.index % 5) * 700; easing.type: Easing.InOutSine }
                    }
                }
            }
        }

        // Living Mandelbrot micro-detail cosmic aurora shimmering subtly right through
        // the dark starry night sky (transparent alpha=0 over deep space, fading cleanly
        // above the lunar ground & keeping the Astronaut / Astronomer razor-sharp!).
        // qmllint disable import unresolved-type
        FractalBackdrop {
            id: fractalSwirl
            anchors.fill: parent
            visible: root.showHomeScene && skin.fractalEnabled
            running: visible && backend.ambientMode
            skyOverlayMode: true
            baseColor: theme.canvas
            accentColor: theme.accent
            secondaryColor: skin.secondaryColor
            centerX: skin.fractalCenterX
            centerY: skin.fractalCenterY
            zoomFactor: skin.fractalZoom
            lightMode: theme.light
            intensity: backend.ambientMode ? skin.fractalIntensity : 0.28
        }

        // Real-time zero-gravity waving flag / ceremonial banner pinned to the skin's landmark.
        WavingFlag {
            id: lunarWavingFlag
            // Reserve the full parallax range so pointer motion cannot toggle the flag.
            readonly property real depth: 1.15
            readonly property real anchorX: root.bgX + root.bgW * skin.flagX
            readonly property real anchorY: root.bgY + root.bgH * skin.flagY
            readonly property real reachX: lunarScene.travelX * depth
            readonly property real reachY: lunarScene.travelY * depth
            readonly property real heroTop: heroCol.y - heroOverlay.contentY
            readonly property bool overlapsHero: anchorX - reachX < heroCol.x + heroCol.width
                                                  && anchorX + width + reachX > heroCol.x
                                                  && anchorY - reachY < heroTop + heroCol.height
                                                  && anchorY + height + reachY > heroTop
            visible: root.showHomeScene && skin.flagEnabled
                     && (!heroOverlay.visible || !overlapsHero)
            running: visible && backend.ambientMode
            source: skin.flagArtUrl
            x: anchorX + lunarScene.parallaxX * depth
            y: anchorY + lunarScene.parallaxY * depth
            width: root.bgW * skin.flagWidth
            height: root.bgH * skin.flagHeight
            amplitude: skin.flagAmplitude
            speed: skin.flagSpeed
            opacity: theme.light ? 0.45 : 0.98
        }
        // qmllint enable import unresolved-type

        // Declarative Celestial Motion & Floating Brand Seal (powers Solunaria's living
        // Gaia-BH21 eclipse rings, Star of Inanna astrolabe halo, & levitating hammered-gold ai[▶] seal!).
        Item {
            id: celestialLayer
            anchors.fill: parent
            visible: root.showHomeScene && skin.celestialEnabled
            readonly property bool animOn: visible && backend.ambientMode
            readonly property real spd: Math.max(0.2, skin.celestialSpeed)

            // 1. Star of Inanna slow counter-rotating golden celestial shimmer halo
            Item {
                readonly property real d: root.bgH * skin.celestialStarRadius * 2.0
                x: root.bgX + root.bgW * skin.celestialStarX - d * 0.5
                y: root.bgY + root.bgH * skin.celestialStarY - d * 0.5
                width: d
                height: d
                opacity: theme.light ? 0.35 : 0.78

                Rectangle {
                    anchors.fill: parent
                    radius: width * 0.5
                    color: "transparent"
                    border.width: 1.2
                    border.color: Qt.rgba(theme.accent.r, theme.accent.g, theme.accent.b, 0.42)

                    RotationAnimator on rotation {
                        from: 0; to: -360
                        duration: Math.round(44000 / celestialLayer.spd)
                        loops: Animation.Infinite
                        running: celestialLayer.animOn
                    }

                    // Four orbital astrolabe beads around the Star of Inanna
                    Repeater {
                        model: 4
                        Rectangle {
                            required property int index
                            readonly property real ang: index * Math.PI * 0.5
                            width: 4; height: 4; radius: 2
                            color: index % 2 === 0 ? theme.accent : skin.secondaryColor
                            x: parent.width * 0.5 + Math.cos(ang) * (parent.width * 0.5 - 2) - 2
                            y: parent.height * 0.5 + Math.sin(ang) * (parent.height * 0.5 - 2) - 2
                        }
                    }
                }
            }

            // 2. Gaia-BH21 Black Hole Eclipse — living concentric rotating accretion rings
            Item {
                id: eclipseCore
                readonly property real d: root.bgH * skin.celestialRingRadius * 2.0
                x: root.bgX + root.bgW * skin.celestialX - d * 0.5
                y: root.bgY + root.bgH * skin.celestialY - d * 0.5
                width: d
                height: d

                // Outer golden orbital ring with sweeping turquoise star beacon
                Rectangle {
                    anchors.fill: parent
                    radius: width * 0.5
                    color: "transparent"
                    border.width: 1.5
                    border.color: Qt.rgba(theme.accent.r, theme.accent.g, theme.accent.b, 0.46)

                    RotationAnimator on rotation {
                        from: 0; to: 360
                        duration: Math.round(28000 / celestialLayer.spd)
                        loops: Animation.Infinite
                        running: celestialLayer.animOn
                    }

                    Rectangle {
                        width: 6; height: 6; radius: 3
                        color: skin.secondaryColor
                        anchors.horizontalCenter: parent.horizontalCenter
                        anchors.top: parent.top
                        anchors.topMargin: -3
                    }

                    Rectangle {
                        width: 4; height: 4; radius: 2
                        color: theme.accent
                        anchors.horizontalCenter: parent.horizontalCenter
                        anchors.bottom: parent.bottom
                        anchors.bottomMargin: -2
                    }
                }

                // Inner tilted elliptical harmonic orbit ring
                Rectangle {
                    anchors.centerIn: parent
                    width: parent.width * 1.38
                    height: parent.height * 0.46
                    radius: height * 0.5
                    color: "transparent"
                    border.width: 1.2
                    border.color: Qt.rgba(skin.secondaryColor.r, skin.secondaryColor.g, skin.secondaryColor.b, 0.42)
                    rotation: -18

                    SequentialAnimation on opacity {
                        running: celestialLayer.animOn
                        loops: Animation.Infinite
                        NumberAnimation { from: 0.35; to: 0.85; duration: 3600; easing.type: Easing.InOutSine }
                        NumberAnimation { from: 0.85; to: 0.35; duration: 3600; easing.type: Easing.InOutSine }
                    }
                }
            }

            // 3. Levitating Hammered-Gold Official `ai [▶]` Seal suspended in harmonic resonance
            //    beneath the Gaia-BH21 eclipse (uniquely fitting Solunaria & always above the TV!).
            Item {
                id: celestialLogoHost
                property real floatOffset: 0
                property real swayAngle: 0
                width: Math.min(root.width * 0.34, root.bgW * skin.celestialLogoWidth)
                height: width * (120.0 / 420.0)
                x: Math.max(16, Math.min(root.width - width - 16, root.bgX + root.bgW * skin.celestialX - width * 0.5))
                y: root.bgY + root.bgH * (skin.celestialY + skin.celestialLogoOffsetY) - height * 0.5 + floatOffset
                opacity: theme.light ? 0.55 : 0.96

                transform: Rotation {
                    origin.x: celestialLogoHost.width * 0.5
                    origin.y: celestialLogoHost.height * 0.5
                    axis { x: 0; y: 1; z: 0 }
                    angle: celestialLogoHost.swayAngle
                }

                SequentialAnimation on floatOffset {
                    running: celestialLayer.animOn
                    loops: Animation.Infinite
                    NumberAnimation { from: -4.5; to: 4.5; duration: 3800; easing.type: Easing.InOutSine }
                    NumberAnimation { from: 4.5; to: -4.5; duration: 3800; easing.type: Easing.InOutSine }
                }

                SequentialAnimation on swayAngle {
                    running: celestialLayer.animOn
                    loops: Animation.Infinite
                    NumberAnimation { from: -9; to: 9; duration: 5400; easing.type: Easing.InOutSine }
                    NumberAnimation { from: 9; to: -9; duration: 5400; easing.type: Easing.InOutSine }
                }

                Image {
                    anchors.fill: parent
                    source: skin.celestialArtUrl
                    sourceSize.width: 420
                    sourceSize.height: 120
                    fillMode: Image.PreserveAspectFit
                    smooth: true
                }
            }
        }

        // Subtle breathing night-sky starlight glints across BOTH themes (zero noise, 60fps light touch).
        Repeater {
            model: (root.showHomeScene && backend.ambientMode && !theme.light) ? [
                { nx: 0.08, ny: 0.14, sz: 2.5, dur: 2900 },
                { nx: 0.36, ny: 0.09, sz: 3.0, dur: 3700 },
                { nx: 0.44, ny: 0.26, sz: 2.0, dur: 2400 },
                { nx: 0.61, ny: 0.11, sz: 2.8, dur: 4100 },
                { nx: 0.66, ny: 0.24, sz: 2.2, dur: 3200 },
                { nx: 0.88, ny: 0.09, sz: 2.6, dur: 3500 }
            ] : []

            Rectangle {
                required property var modelData
                x: root.bgX + root.bgW * modelData.nx
                y: root.bgY + root.bgH * modelData.ny
                width: modelData.sz
                height: modelData.sz
                radius: modelData.sz * 0.5
                color: theme.foreground
                opacity: 0.18

                SequentialAnimation on opacity {
                    running: root.showHomeScene && backend.ambientMode
                    loops: Animation.Infinite
                    NumberAnimation { from: 0.10; to: 0.78; duration: modelData.dur; easing.type: Easing.InOutSine }
                    NumberAnimation { from: 0.78; to: 0.10; duration: modelData.dur; easing.type: Easing.InOutSine }
                }
            }
        }

        // Subtle cosmic vignette keeping the bottom floating dock crystal clear
        // without darkening the Astronaut, Waving Flag, or Solunaria Observatory.
        Rectangle {
            anchors.fill: parent
            gradient: Gradient {
                GradientStop { position: 0.0; color: Qt.rgba(theme.canvas.r, theme.canvas.g, theme.canvas.b, theme.light ? 0.34 : 0.24) }
                GradientStop { position: 0.22; color: "transparent" }
                GradientStop { position: 0.68; color: Qt.rgba(theme.canvas.r, theme.canvas.g, theme.canvas.b, 0.08) }
                GradientStop { position: 0.87; color: Qt.rgba(theme.canvas.r, theme.canvas.g, theme.canvas.b, theme.light ? 0.76 : 0.78) }
                GradientStop { position: 1.0; color: Qt.rgba(theme.canvas.r, theme.canvas.g, theme.canvas.b, theme.light ? 0.94 : 0.95) }
            }
        }

        // Subtle breathing Gaussian light spill cast from the floating TV onto the watcher.
        Item {
            id: visorSpill
            property real breath: 1.0
            visible: root.videoInHome && root.tvAngled && backend.ambientMode && skin.tvAmbientSpill
            x: root.tvX + root.tvW * 0.55
            y: root.tvY - root.tvH * 0.32
            width: Math.max(160, (root.bgX + root.bgW * 0.86) - x)
            height: root.tvH * 1.60
            opacity: root.videoInHome ? (0.22 * breath) : 0.0
            Behavior on opacity { NumberAnimation { duration: 380 } }

            SequentialAnimation on breath {
                running: visorSpill.visible
                loops: Animation.Infinite
                NumberAnimation { from: 0.84; to: 1.16; duration: 3400; easing.type: Easing.InOutSine }
                NumberAnimation { from: 1.16; to: 0.84; duration: 3400; easing.type: Easing.InOutSine }
            }

            Rectangle {
                id: spillCore
                anchors.centerIn: parent
                width: parent.width * 0.62
                height: parent.height * 0.52
                radius: height * 0.5
                color: theme.accent
                visible: false
            }

            MultiEffect {
                anchors.fill: parent
                source: spillCore
                blurEnabled: true
                blur: 1.0
                blurMax: 64
            }
        }
    }

    // Layer 2: Unified Persistent Live Video Player.
    // - On Home (when a channel is playing): floats cleanly above the full-screen skin backdrop.
    // - In Compact Shell ("Minimize UI") or Fullscreen: fills 0,0,W,H cleanly with zero reload!
    Item {
        id: videoFrame
        objectName: "lunarVideoFrame"
        visible: backend.playbackRequested
        x: root.videoInHome ? root.tvX : 0
        y: root.videoInHome ? root.tvY : 0
        width: root.videoInHome ? root.tvW : root.width
        height: root.videoInHome ? root.tvH : root.height
        z: root.videoInHome ? 6 : 2

        Behavior on x { enabled: !root.compactShell && !Tokens.reducedMotion && root._allowFrameAnim; NumberAnimation { duration: Tokens.animMs(280); easing.type: Easing.OutCubic } }
        Behavior on y { enabled: !root.compactShell && !Tokens.reducedMotion && root._allowFrameAnim; NumberAnimation { duration: Tokens.animMs(280); easing.type: Easing.OutCubic } }
        Behavior on width { enabled: !root.compactShell && !Tokens.reducedMotion && root._allowFrameAnim; NumberAnimation { duration: Tokens.animMs(280); easing.type: Easing.OutCubic } }
        Behavior on height { enabled: !root.compactShell && !Tokens.reducedMotion && root._allowFrameAnim; NumberAnimation { duration: Tokens.animMs(280); easing.type: Easing.OutCubic } }

        // Subtle 3D Y-axis perspective tilt so the floating TV faces the watcher on wide screens!
        transform: Rotation {
            origin.x: videoFrame.width * 0.5
            origin.y: videoFrame.height * 0.5
            axis { x: 0; y: 1; z: 0 }
            angle: (root.videoInHome && root.tvAngled) ? skin.tvPerspectiveAngle : 0.0
            Behavior on angle { enabled: !Tokens.reducedMotion; NumberAnimation { duration: Tokens.animMs(320); easing.type: Easing.OutQuint } }
        }

        // Obsidian OLED cinema backing so the floating player looks solid while switching tracks.
        Rectangle {
            anchors.fill: parent
            radius: root.videoInHome ? skin.tvBezelRadius : 0
            color: Qt.rgba(0.03, 0.03, 0.05, 0.94)
            visible: root.videoInHome
        }

        Loader {
            id: playerLoader
            anchors.fill: parent
            active: backend.playbackRequested

            sourceComponent: Item {
                id: videoLayer
                anchors.fill: parent

                MediaPlayer {
                    id: mediaPlayer
                    source: backend.localPlaybackUrl
                    playbackRate: backend.currentLive ? 1.0 : backend.playbackRate
                    audioOutput: AudioOutput {
                        volume: backend.volume
                        muted: backend.muted
                    }
                    audioBufferOutput: backend.audioMeter.audioOutput
                    videoOutput: stageVideoOutput

                    function publishTelemetry() {
                        let res = ""
                        const sz = metaData.value(MediaMetaData.Resolution)
                        if (sz && sz.width > 0 && sz.height > 0)
                            res = sz.width + "×" + sz.height
                        const vc = String(metaData.stringValue(MediaMetaData.VideoCodec) || "")
                        const ac = String(metaData.stringValue(MediaMetaData.AudioCodec) || "")
                        backend.updateMediaTelemetry(res, vc, ac, bufferProgress)
                    }

                    function performSeek(targetMs) {
                        if (!seekable || duration <= 0)
                            return
                        const clamped = Math.max(0, Math.min(duration, Math.round(targetMs)))
                        position = clamped
                        backend.updateMediaTimeline(clamped, duration, seekable, true)
                    }

                    onSourceChanged: {
                        stallWatchdog.stop()
                        root.mainVideoReady = false
                        root.isBuffering = false
                        root.subtitleCount = 0
                        root.activeSubtitleIndex = -1
                        backend.updateMediaTimeline(0, 0, false, false)
                        if (source.toString().length > 0) {
                            play()
                            stallWatchdog.arm()
                        } else {
                            stop()
                        }
                    }
                    onPlaybackStateChanged: {
                        const playingNow = (playbackState === MediaPlayer.PlayingState)
                        root.isPlaying = playingNow
                        backend.playing = playingNow
                        if (!playingNow) {
                            stallWatchdog.stop()
                        } else if (mediaStatus === MediaPlayer.BufferedMedia || mediaStatus === MediaPlayer.LoadedMedia) {
                            stallWatchdog.stop()
                            root.mainVideoReady = true
                            root.isBuffering = false
                        } else if (source.toString().length > 0 && !backend.loading) {
                            stallWatchdog.arm()
                        }
                    }
                    onPositionChanged: function(pos) {
                        if (pos > 0 && !root.mainVideoReady && playbackState === MediaPlayer.PlayingState) {
                            stallWatchdog.stop()
                            root.mainVideoReady = true
                            root.isBuffering = false
                        }
                        backend.updateMediaTimeline(pos, duration, seekable, false)
                    }
                    onDurationChanged: function(dur) {
                        backend.updateMediaTimeline(position, dur, seekable, false)
                    }
                    onSeekableChanged: function(isSeekable) {
                        backend.updateMediaTimeline(position, duration, isSeekable, false)
                    }
                    onTracksChanged: {
                        root.subtitleCount = subtitleTracks ? subtitleTracks.length : 0
                        root.activeSubtitleIndex = activeSubtitleTrack
                    }
                    onActiveSubtitleTrackChanged: {
                        root.activeSubtitleIndex = activeSubtitleTrack
                    }
                    onMediaStatusChanged: {
                        const hasSource = source.toString().length > 0
                        const stalledOrWait = (mediaStatus === MediaPlayer.BufferingMedia
                                               || mediaStatus === MediaPlayer.StalledMedia
                                               || mediaStatus === MediaPlayer.LoadingMedia)
                        root.isBuffering = hasSource && stalledOrWait && !backend.loading && backend.errorText.length === 0
                        if (playbackState === MediaPlayer.PlayingState
                            && (mediaStatus === MediaPlayer.BufferedMedia || mediaStatus === MediaPlayer.LoadedMedia)) {
                            root.mainVideoReady = true
                            stallWatchdog.stop()
                        } else if (mediaStatus === MediaPlayer.NoMedia) {
                            root.mainVideoReady = false
                            stallWatchdog.stop()
                        } else if (hasSource && stalledOrWait && !backend.loading
                                   && playbackState === MediaPlayer.PlayingState) {
                            if (!stallWatchdog.running)
                                stallWatchdog.arm()
                        } else {
                            stallWatchdog.stop()
                        }
                        if (mediaStatus === MediaPlayer.EndOfMedia)
                            backend.handleMediaEnded()
                    }
                    onMetaDataChanged: publishTelemetry()
                    onBufferProgressChanged: publishTelemetry()
                    onErrorOccurred: function(err, errStr) {
                        stallWatchdog.stop()
                        root.isBuffering = false
                        if (err !== MediaPlayer.NoError)
                            backend.reportPlaybackError(errStr)
                    }
                    Component.onCompleted: {
                        if (source.toString().length > 0) {
                            play()
                            stallWatchdog.arm()
                        }
                    }
                    Component.onDestruction: {
                        stallWatchdog.stop()
                        root.mainVideoReady = false
                        root.isPlaying = false
                        root.isBuffering = false
                        root.subtitleCount = 0
                        root.activeSubtitleIndex = -1
                        backend.playing = false
                    }
                }

                Timer {
                    id: stallWatchdog
                    interval: 16000
                    repeat: false
                    property real lastBuf: -1
                    property real lastPos: -1
                    function arm() {
                        lastBuf = mediaPlayer.bufferProgress
                        lastPos = mediaPlayer.position
                        restart()
                    }
                    onTriggered: {
                        if (mediaPlayer.playbackState !== MediaPlayer.PlayingState || backend.loading)
                            return
                        // If buffer or playback position made real progress during the window, re-arm instead of false-stalling.
                        if (mediaPlayer.position > lastPos + 250 || mediaPlayer.bufferProgress > lastBuf + 0.08) {
                            arm()
                            return
                        }
                        const hung = mediaPlayer.source.toString().length > 0
                                     && (mediaPlayer.mediaStatus === MediaPlayer.StalledMedia
                                         || mediaPlayer.mediaStatus === MediaPlayer.BufferingMedia
                                         || mediaPlayer.mediaStatus === MediaPlayer.LoadingMedia
                                         || !root.mainVideoReady)
                        if (hung)
                            backend.reportPlaybackError(qsTr("Stream stalled — reconnecting"))
                    }
                }

                Connections {
                    target: root
                    function onTogglePlayPauseSignal() {
                        if (mediaPlayer.playbackState === MediaPlayer.PlayingState)
                            mediaPlayer.pause()
                        else
                            mediaPlayer.play()
                    }
                    function onPlaySignal() { mediaPlayer.play() }
                    function onPauseSignal() { mediaPlayer.pause() }
                    function onSeekToMsSignal(posMs) { mediaPlayer.performSeek(posMs) }
                    function onSeekDeltaMsSignal(deltaMs) {
                        if (!mediaPlayer.seekable || mediaPlayer.duration <= 0)
                            return
                        mediaPlayer.performSeek(mediaPlayer.position + deltaMs)
                        const secs = Math.round(deltaMs / 1000)
                        root.seekFeedbackRequested((secs >= 0 ? "+" : "") + secs + "s")
                    }
                    function onToggleSubtitlesSignal() {
                        const count = mediaPlayer.subtitleTracks ? mediaPlayer.subtitleTracks.length : 0
                        if (count <= 0)
                            return
                        const nextTrack = mediaPlayer.activeSubtitleTrack + 1 >= count ? -1 : mediaPlayer.activeSubtitleTrack + 1
                        mediaPlayer.activeSubtitleTrack = nextTrack
                        backend.showToast(nextTrack < 0 ? qsTr("Captions off") : qsTr("Captions on (track %1)").arg(nextTrack + 1))
                    }
                }

                Connections {
                    target: backend
                    function onExternalPlayPauseRequested() {
                        if (mediaPlayer.playbackState === MediaPlayer.PlayingState)
                            mediaPlayer.pause()
                        else
                            mediaPlayer.play()
                    }
                    function onExternalPlayRequested() { mediaPlayer.play() }
                    function onExternalPauseRequested() { mediaPlayer.pause() }
                    function onExternalSeekRequested(posMs) {
                        if (!backend.currentLive)
                            mediaPlayer.performSeek(posMs)
                    }
                    function onExternalSeekDeltaRequested(deltaMs) {
                        if (!backend.currentLive)
                            mediaPlayer.performSeek(mediaPlayer.position + deltaMs)
                    }
                }

                ShaderEffectSource {
                    id: ambientVideoSource
                    visible: false
                    sourceItem: stageVideoOutput
                    live: !root.compactShell && (backend.ambientMode || backend.aspectMode === 0) && stageVideoOutput.visible
                    textureSize: Qt.size(160, 90)
                }

                // Ambient Cinema Edge: fills non-16:9 desktop margins (e.g. 3:2, 16:10, ultrawide, tiled)
                // with a soft, GPU-blurred real-time color bleed from the live video instead of dead black bars!
                MultiEffect {
                    anchors.fill: parent
                    anchors.margins: root.videoInHome ? -44 : 0
                    source: ambientVideoSource
                    visible: !root.compactShell && (root.videoInHome ? backend.ambientMode : (backend.aspectMode === 0))
                    blurEnabled: true
                    blur: 1.0
                    blurMax: root.videoInHome ? 36 : 64
                    saturation: root.videoInHome ? 0.55 : 0.38
                    opacity: root.videoInHome ? 0.65 : 0.58
                }

                // Subtle dark cinema veil over the Ambient Cinema Edge so the crisp 16:9 frame pops
                Rectangle {
                    anchors.fill: parent
                    visible: !root.compactShell && !root.videoInHome && backend.aspectMode === 0
                    color: Qt.rgba(theme.chassis.r, theme.chassis.g, theme.chassis.b, 0.42)
                }

                Item {
                    id: roundedScreenMask
                    anchors.fill: parent
                    visible: false
                    layer.enabled: root.videoInHome

                    Rectangle {
                        anchors.fill: parent
                        radius: skin.tvBezelRadius > 0 ? skin.tvBezelRadius : 12
                        color: "#ffffff"
                    }
                }

                Item {
                    id: videoSurfaceClip
                    anchors.fill: parent
                    layer.enabled: root.videoInHome
                    layer.effect: MultiEffect {
                        maskEnabled: true
                        maskSource: roundedScreenMask
                    }

                    VideoOutput {
                        id: stageVideoOutput
                        objectName: "stageVideoOutput"
                        anchors.fill: parent
                        fillMode: (root.videoInHome || root.compactShell || backend.aspectMode === 1)
                                  ? VideoOutput.PreserveAspectCrop
                                  : VideoOutput.PreserveAspectFit
                    }
                }
            }
        }

        // Instant Local Pre-Roll & Bezz Broadcast Bumper Video Layer!
        // Plays a local H.264 Bezz loop (checking watch, walking lunar beat, cueing booth decks)
        // instantaneously whenever connecting, resolving, switching, buffering, or retrying —
        // zero boring spinning loaders, and pauses automatically once live frames crossfade in!
        Loader {
            id: prerollLoader
            anchors.fill: parent
            z: 2
            active: backend.playbackRequested && backend.currentPrerollUrl.toString().length > 0
                    && (root.showPrerollLoop || root.prerollKeepAlive)
            opacity: root.showPrerollLoop ? 1.0 : 0.0
            visible: opacity > 0.01
            Behavior on opacity { NumberAnimation { duration: 280; easing.type: Easing.OutCubic } }

            sourceComponent: Item {
                anchors.fill: parent

                MediaPlayer {
                    id: prerollPlayer
                    source: backend.currentPrerollUrl
                    loops: MediaPlayer.Infinite
                    videoOutput: prerollVideoOutput

                    function syncPlay() {
                        if (root.showPrerollLoop && source.toString().length > 0)
                            play()
                        else
                            pause()
                    }

                    onSourceChanged: syncPlay()
                    Component.onCompleted: syncPlay()
                    Component.onDestruction: {
                        stop()
                        videoOutput = null
                    }
                }

                Connections {
                    target: root
                    function onShowPrerollLoopChanged() {
                        prerollPlayer.syncPlay()
                    }
                }

                Item {
                    id: prerollMask
                    anchors.fill: parent
                    visible: false
                    layer.enabled: root.videoInHome

                    Rectangle {
                        anchors.fill: parent
                        radius: 12
                        color: "#ffffff"
                    }
                }

                Item {
                    anchors.fill: parent
                    layer.enabled: root.videoInHome
                    layer.effect: MultiEffect {
                        maskEnabled: true
                        maskSource: prerollMask
                    }

                    VideoOutput {
                        id: prerollVideoOutput
                        anchors.fill: parent
                        fillMode: VideoOutput.PreserveAspectCrop
                    }
                }
            }
        }

        // Scoped strictly to the active video frame (Home floating TV, Compact detached
        // player, AND Fullscreen cinema) so scrolling on Home cards / backdrop never
        // hijacks audio. Smooth pixelDelta accumulation for touchpads + crisp wheel steps.
        WheelHandler {
            enabled: backend.playbackRequested && backend.wheelVolumeEnabled
            acceptedDevices: PointerDevice.Mouse | PointerDevice.TouchPad
            property real pixelAccum: 0
            property double lastWheelMs: 0
            onWheel: function(event) {
                const now = Date.now()
                if (now - lastWheelMs > 250)
                    pixelAccum = 0
                lastWheelMs = now
                if (event.pixelDelta && Math.abs(event.pixelDelta.y) > 0) {
                    if ((pixelAccum > 0 && event.pixelDelta.y < 0) || (pixelAccum < 0 && event.pixelDelta.y > 0))
                        pixelAccum = 0
                    pixelAccum += event.pixelDelta.y
                    if (Math.abs(pixelAccum) >= 36) {
                        const rawSteps = Math.trunc(pixelAccum / 36)
                        const steps = Math.max(-2, Math.min(2, rawSteps))
                        pixelAccum -= rawSteps * 36
                        backend.adjustVolume(steps * 0.05)
                        root.volumeWheelAdjusted()
                    }
                    event.accepted = true
                    return
                }
                const dy = event.angleDelta.y
                if (Math.abs(dy) < 15)
                    return
                backend.adjustVolume(dy > 0 ? 0.05 : -0.05)
                root.volumeWheelAdjusted()
                event.accepted = true
            }
        }

        // Sleek floating player bezel & inline controls (Home Lunar TV, Compact Detached Player,
        // and Tiled-Bottom Bezz Split Player — consistent hover controls across every view!).
        Rectangle {
            id: playerBezel
            objectName: "playerBezel"
            anchors.fill: parent
            z: 4
            radius: root.videoInHome ? 12 : 0
            color: "transparent"
            border.width: root.videoInHome ? (playerBezel.pointerInside ? 2 : 1) : (root.compactShell && playerBezel.showPlayerControls ? 1 : 0)
            border.color: (playerBezel.pointerInside || (root.compactShell && playerBezel.showPlayerControls))
                          ? theme.accent
                          : Qt.rgba(theme.foreground.r, theme.foreground.g, theme.foreground.b, 0.18)
            visible: root.inlinePlayerControls
            onVisibleChanged: {
                if (!visible) {
                    pointerInside = false
                    compactMotionActive = false
                    playerIdleTimer.stop()
                    playerHoverGrace.stop()
                }
            }
            Behavior on border.color { ColorAnimation { duration: Tokens.durationFast } }

            // Wayland-proof hover & reveal state: driven by a top-layer non-blocking HoverHandler
            // (z: 50, placed after all child MouseAreas/buttons so child hover-acceptors can NEVER
            // starve it!) plus pointChanged wake for Hyprland window-resize/move transitions.
            property bool pointerInside: false
            property bool compactMotionActive: false

            function pulseControls() {
                compactMotionActive = true
                arrivalPulseTimer.restart()
                playerIdleTimer.restart()
            }

            Timer {
                id: playerHoverGrace
                interval: 280
                repeat: false
            }

            Timer {
                id: arrivalPulseTimer
                interval: 2400
                repeat: false
            }

            Timer {
                id: playerIdleTimer
                interval: 2600
                repeat: false
                onTriggered: {
                    if ((root.compactShell || root.videoInHome) && !inlineScrubber.pressed && !inlineVolumeCtrl.dragging)
                        playerBezel.compactMotionActive = false
                }
            }

            readonly property bool pausedVisible: !root.isPlaying && root.mainVideoReady
                                                  && !backend.loading && !root.isBuffering
            readonly property bool showPlayerControls: {
                if (arrivalPulseTimer.running || inlineScrubber.pressed || inlineVolumeCtrl.dragging || pausedVisible)
                    return true
                if (root.compactShell || root.videoInHome)
                    return (tvHover.hovered || pointerInside || playerHoverGrace.running)
                           && (compactMotionActive || playerHoverGrace.running || !backend.autoHideHud)
                return tvHover.hovered || pointerInside || playerHoverGrace.running
            }

            // Soft cinema gradient overlay on hover for crisp readability of inline player controls.
            Rectangle {
                anchors.fill: parent
                radius: root.videoInHome ? 12 : 0
                opacity: playerBezel.showPlayerControls ? 1.0 : 0.0
                Behavior on opacity { NumberAnimation { duration: Tokens.durationFast } }
                gradient: Gradient {
                    GradientStop { position: 0.0; color: Qt.rgba(0, 0, 0, 0.62) }
                    GradientStop { position: 0.30; color: "transparent" }
                    GradientStop { position: 0.60; color: "transparent" }
                    GradientStop { position: 1.0; color: Qt.rgba(0, 0, 0, 0.84) }
                }
            }

            // Interactive surface:
            // - In Compact Shell ("Minimize UI"): drag ANYWHERE past 6px to move the floating
            //   desktop player (preserving clean double-click-to-fullscreen on Wayland!);
            //   right-click restores the full app shell; double-click toggles fullscreen.
            // - In Home Lunar TV & Tiled-Bottom split: click toggles play/pause, double-click toggles fullscreen.
            MouseArea {
                anchors.fill: parent
                enabled: root.inlinePlayerControls
                hoverEnabled: true
                acceptedButtons: Qt.LeftButton | Qt.RightButton
                cursorShape: (!playerBezel.showPlayerControls && backend.autoHideHud && root.isPlaying && !root.compactShell)
                             ? Qt.BlankCursor
                             : (root.compactShell ? Qt.OpenHandCursor : Qt.PointingHandCursor)
                onEntered: {
                    playerBezel.pointerInside = true
                    playerBezel.compactMotionActive = true
                    playerIdleTimer.restart()
                    playerHoverGrace.stop()
                }
                onExited: {
                    if (!tvHover.hovered) {
                        playerBezel.pointerInside = false
                        playerHoverGrace.restart()
                    }
                }
                property real pressX: 0
                property real pressY: 0
                property bool dragStarted: false
                onPressed: function(mouse) {
                    pressX = mouse.x
                    pressY = mouse.y
                    dragStarted = false
                    if ((root.compactShell || root.videoInHome) && mouse.button === Qt.LeftButton) {
                        playerBezel.pointerInside = true
                        playerBezel.compactMotionActive = true
                        playerIdleTimer.restart()
                    }
                }
                onPositionChanged: function(mouse) {
                    playerBezel.compactMotionActive = true
                    playerIdleTimer.restart()
                    if (root.compactShell && pressed && !dragStarted && (mouse.buttons & Qt.LeftButton)) {
                        const dx = mouse.x - pressX
                        const dy = mouse.y - pressY
                        if (dx * dx + dy * dy >= 36) {
                            dragStarted = true
                            root.startDragWindowRequested()
                        }
                    }
                }
                onClicked: function(mouse) {
                    if (dragStarted)
                        return
                    if (root.compactShell && mouse.button === Qt.RightButton) {
                        root.toggleCompactShellRequested()
                        return
                    }
                    if (!root.compactShell && mouse.button === Qt.LeftButton)
                        root.togglePlayPauseSignal()
                }
                onDoubleClicked: function(mouse) {
                    if (mouse.button === Qt.LeftButton)
                        root.toggleFullscreenRequested()
                }
            }

            // Subtle frosted center Play glyph when paused so a paused stream never looks frozen.
            Rectangle {
                id: centerPausedGlyph
                anchors.centerIn: parent
                width: root.compactShell ? 46 : 56
                height: width
                radius: width / 2
                color: Qt.rgba(theme.canvas.r, theme.canvas.g, theme.canvas.b, 0.72)
                border.width: 1.5
                border.color: theme.accent
                opacity: playerBezel.pausedVisible ? 1.0 : 0.0
                visible: opacity > 0.01
                scale: centerPauseMouse.containsMouse ? 1.08 : 1.0
                Behavior on opacity { NumberAnimation { duration: Tokens.durationFast } }
                Behavior on scale { NumberAnimation { duration: Tokens.durationMicro } }

                Icon {
                    anchors.centerIn: parent
                    anchors.horizontalCenterOffset: 2
                    name: "play"
                    size: root.compactShell ? 20 : 24
                    color: theme.accent
                }

                MouseArea {
                    id: centerPauseMouse
                    anchors.fill: parent
                    hoverEnabled: true
                    cursorShape: Qt.PointingHandCursor
                    onClicked: root.togglePlayPauseSignal()
                }
            }

            // Top-left NOW PLAYING micro-pill (appears on hover)
            Rectangle {
                anchors.top: parent.top
                anchors.left: parent.left
                anchors.margins: 10
                implicitWidth: Math.min(tvBadgeRow.implicitWidth + 16, Math.max(110, parent.width - (root.compactShell ? 148 : 116)))
                implicitHeight: 28
                radius: 14
                color: Qt.rgba(theme.canvas.r, theme.canvas.g, theme.canvas.b, 0.82)
                border.width: 1
                border.color: Qt.rgba(theme.foreground.r, theme.foreground.g, theme.foreground.b, 0.16)
                opacity: playerBezel.showPlayerControls ? 1.0 : 0.0
                visible: opacity > 0.01
                Behavior on opacity { NumberAnimation { duration: Tokens.durationFast } }

                RowLayout {
                    id: tvBadgeRow
                    anchors.fill: parent
                    anchors.leftMargin: 8
                    anchors.rightMargin: 6
                    spacing: 6

                    Rectangle {
                        implicitWidth: 7
                        implicitHeight: 7
                        radius: 4
                        color: backend.currentLive ? theme.liveColor : theme.accent

                        SequentialAnimation on opacity {
                            running: root.inlinePlayerControls && root.isPlaying
                            loops: Animation.Infinite
                            NumberAnimation { from: 1.0; to: 0.35; duration: 900; easing.type: Easing.InOutSine }
                            NumberAnimation { from: 0.35; to: 1.0; duration: 900; easing.type: Easing.InOutSine }
                        }
                    }

                    Text {
                        Layout.fillWidth: true
                        textFormat: Text.PlainText
                        text: backend.currentIsSmart && backend.currentSmartTrackTitle.length > 0
                              ? (backend.currentTitle + " · " + backend.currentSmartTrackTitle)
                              : (backend.currentTitle.length > 0 ? backend.currentTitle : qsTr("Now Playing"))
                        font.family: Tokens.sansFamily
                        font.pixelSize: 11
                        font.weight: Font.DemiBold
                        color: theme.foreground
                        elide: Text.ElideRight
                    }

                    IconButton {
                        visible: backend.currentChannelId.length > 0
                        iconName: backend.currentFavorite ? "star-filled" : "star"
                        iconSize: 12
                        buttonSize: 22
                        circular: true
                        active: backend.currentFavorite
                        tooltip: qsTr("Toggle favorite")
                        onClicked: backend.toggleFavorite(backend.currentChannelId)
                    }
                }
            }

            // Top-right contextual action pill (Compact Shell: Restore; Smart Playlist: Edit)
            Rectangle {
                anchors.top: parent.top
                anchors.right: parent.right
                anchors.margins: 10
                implicitWidth: tvTopRightRow.implicitWidth + (root.compactShell ? 10 : 8)
                implicitHeight: 30
                radius: 15
                color: Qt.rgba(theme.canvas.r, theme.canvas.g, theme.canvas.b, 0.84)
                border.width: 1
                border.color: root.compactShell ? theme.accent : Qt.rgba(theme.foreground.r, theme.foreground.g, theme.foreground.b, 0.16)
                opacity: (playerBezel.showPlayerControls && (root.compactShell || backend.currentIsSmart)) ? 1.0 : 0.0
                visible: opacity > 0.01
                Behavior on opacity { NumberAnimation { duration: Tokens.durationFast } }

                RowLayout {
                    id: tvTopRightRow
                    anchors.centerIn: parent
                    spacing: 4

                    // Unmistakable Restore App button when minimized to floating player
                    Rectangle {
                        id: compactRestoreChip
                        objectName: "playerCompactRestoreTopBtn"
                        visible: root.compactShell
                        implicitWidth: restoreChipRow.implicitWidth + 14
                        implicitHeight: 24
                        radius: 12
                        color: restoreChipMouse.pressed
                               ? Qt.darker(theme.accent, 1.12)
                               : (restoreChipMouse.containsMouse ? Qt.lighter(theme.accent, 1.08) : theme.accent)

                        RowLayout {
                            id: restoreChipRow
                            anchors.centerIn: parent
                            spacing: 4

                            Icon {
                                name: "external-link"
                                size: 11
                                color: theme.accentForeground
                            }

                            Text {
                                visible: videoFrame.width >= 300
                                text: qsTr("Restore")
                                font.family: Tokens.sansFamily
                                font.pixelSize: 11
                                font.weight: Font.Bold
                                color: theme.accentForeground
                            }
                        }

                        MouseArea {
                            id: restoreChipMouse
                            anchors.fill: parent
                            hoverEnabled: true
                            cursorShape: Qt.PointingHandCursor
                            onClicked: root.toggleCompactShellRequested()
                        }

                        Basic.ToolTip.visible: restoreChipMouse.containsMouse
                        Basic.ToolTip.delay: 350
                        Basic.ToolTip.text: qsTr("Return to full app shell (P or Esc)")
                    }

                    IconButton {
                        visible: !root.compactShell && backend.currentIsSmart
                        iconName: "edit-3"
                        iconSize: 12
                        buttonSize: 24
                        circular: true
                        tooltip: qsTr("Edit smart playlist (E)")
                        onClicked: root.editPlaylistRequested(backend.currentChannelId)
                    }
                }
            }

            // Bottom inline player control bar (Draggable VoD scrub bar + Prev, Play/Pause, Next, Volume, Minimize/Restore, Fullscreen)
            ColumnLayout {
                anchors.left: parent.left
                anchors.right: parent.right
                anchors.bottom: parent.bottom
                anchors.margins: 10
                spacing: 6
                opacity: playerBezel.showPlayerControls ? 1.0 : 0.0
                visible: opacity > 0.01
                Behavior on opacity { NumberAnimation { duration: Tokens.durationFast } }

                // Smooth draggable VoD timeline scrubber right inside the floating player!
                RowLayout {
                    visible: backend.mediaSeekable && backend.mediaDurationMs > 0 && !backend.currentLive
                    Layout.fillWidth: true
                    spacing: 6

                    Text {
                        text: root.formatClock(inlineScrubber.pressed ? inlineScrubber.value : backend.mediaPositionMs)
                        font.family: Tokens.monoFamily
                        font.pixelSize: 10
                        font.weight: Font.Medium
                        color: theme.foreground
                    }

                    Basic.Slider {
                        id: inlineScrubber
                        objectName: "inlineVodScrubber"
                        Layout.fillWidth: true
                        implicitHeight: 18
                        from: 0
                        to: Math.max(1, backend.mediaDurationMs)
                        Binding {
                            target: inlineScrubber
                            property: "value"
                            value: backend.mediaPositionMs
                            when: !inlineScrubber.pressed
                        }
                        onMoved: inlineSeekDebounce.restart()
                        onPressedChanged: {
                            if (!pressed) {
                                inlineSeekDebounce.stop()
                                root.seekToMsSignal(inlineScrubber.value)
                            }
                        }

                        Timer {
                            id: inlineSeekDebounce
                            interval: 100
                            repeat: false
                            onTriggered: root.seekToMsSignal(inlineScrubber.value)
                        }

                        background: Rectangle {
                            x: inlineScrubber.leftPadding
                            y: inlineScrubber.topPadding + inlineScrubber.availableHeight / 2 - height / 2
                            width: inlineScrubber.availableWidth
                            height: (inlineScrubber.hovered || inlineScrubber.pressed) ? 6 : 4
                            radius: height / 2
                            color: Qt.rgba(1, 1, 1, 0.26)
                            Behavior on height { NumberAnimation { duration: Tokens.durationMicro } }

                            Rectangle {
                                width: Math.min(parent.width, parent.width * Math.max(inlineScrubber.visualPosition, backend.bufferProgress))
                                height: parent.height
                                radius: parent.radius
                                color: Qt.rgba(1, 1, 1, 0.34)
                            }

                            Rectangle {
                                width: inlineScrubber.visualPosition * parent.width
                                height: parent.height
                                radius: parent.radius
                                color: theme.accent
                            }
                        }

                        handle: Rectangle {
                            x: inlineScrubber.leftPadding + inlineScrubber.visualPosition * (inlineScrubber.availableWidth - width)
                            y: inlineScrubber.topPadding + inlineScrubber.availableHeight / 2 - height / 2
                            width: (inlineScrubber.hovered || inlineScrubber.pressed) ? 12 : 8
                            height: width
                            radius: width / 2
                            color: theme.foreground
                            border.width: 1.5
                            border.color: theme.accent
                            opacity: (inlineScrubber.hovered || inlineScrubber.pressed) ? 1.0 : 0.85
                            Behavior on width { NumberAnimation { duration: Tokens.durationMicro } }
                        }
                    }

                    Text {
                        text: root.formatClock(backend.mediaDurationMs)
                        font.family: Tokens.monoFamily
                        font.pixelSize: 10
                        color: theme.secondaryText
                    }
                }

                RowLayout {
                    Layout.fillWidth: true
                    spacing: 6

                    // Left transport controls pill
                    Rectangle {
                        implicitWidth: tvLeftRow.implicitWidth + 8
                        implicitHeight: 34
                        radius: 17
                        color: Qt.rgba(theme.canvas.r, theme.canvas.g, theme.canvas.b, 0.82)
                        border.width: 1
                        border.color: Qt.rgba(theme.foreground.r, theme.foreground.g, theme.foreground.b, 0.16)

                        RowLayout {
                            id: tvLeftRow
                            anchors.centerIn: parent
                            spacing: 2

                            IconButton {
                                visible: backend.currentIsSmart && videoFrame.width >= 310
                                iconName: "skip-back"
                                iconSize: 13
                                buttonSize: 28
                                circular: true
                                tooltip: qsTr("Previous track (Shift+P)")
                                onClicked: backend.previousSmartTrack()
                            }

                            IconButton {
                                iconName: root.isPlaying ? "pause" : "play"
                                iconSize: 13
                                buttonSize: 28
                                circular: true
                                tooltip: root.isPlaying ? qsTr("Pause (Space)") : qsTr("Play (Space)")
                                onClicked: root.togglePlayPauseSignal()
                            }

                            IconButton {
                                visible: backend.currentIsSmart && videoFrame.width >= 310
                                iconName: "skip-forward"
                                iconSize: 13
                                buttonSize: 28
                                circular: true
                                tooltip: qsTr("Next track (Shift+N)")
                                onClicked: backend.skipSmartTrack()
                            }

                            VolumeControl {
                                id: inlineVolumeCtrl
                                compact: true
                                showSlider: videoFrame.width >= 380
                                sliderWidth: videoFrame.width >= 500 ? 68 : 52
                                volume: backend.volume
                                muted: backend.muted
                                onVolumeEdited: function(v) {
                                    if (backend.muted && v > 0.01)
                                        backend.muted = false
                                    backend.volume = v
                                }
                                onMuteToggled: {
                                    backend.muted = !backend.muted
                                    root.volumeWheelAdjusted()
                                }
                                onUnityResetRequested: {
                                    backend.resetVolumeUnity()
                                    root.volumeWheelAdjusted()
                                }
                                onWheelAdjusted: function(delta) {
                                    backend.adjustVolume(delta)
                                    root.volumeWheelAdjusted()
                                }
                            }
                        }
                    }

                    Item { Layout.fillWidth: true }

                    // Right shell controls pill: Cast + Minimize/Restore Shell + Fullscreen
                    Rectangle {
                        implicitWidth: tvRightRow.implicitWidth + 8
                        implicitHeight: 34
                        radius: 17
                        color: Qt.rgba(theme.canvas.r, theme.canvas.g, theme.canvas.b, 0.82)
                        border.width: 1
                        border.color: Qt.rgba(theme.foreground.r, theme.foreground.g, theme.foreground.b, 0.16)

                        RowLayout {
                            id: tvRightRow
                            anchors.centerIn: parent
                            spacing: 2

                            IconButton {
                                iconName: "cast"
                                iconSize: 13
                                buttonSize: 28
                                circular: true
                                active: castManager.casting
                                tooltip: qsTr("Cast to TV or screen (C)")
                                onClicked: root.openCastRequested()
                            }

                            IconButton {
                                objectName: "playerCompactToggleBtn"
                                iconName: root.compactShell ? "external-link" : "minimize"
                                iconSize: 13
                                buttonSize: 28
                                circular: true
                                prominent: root.compactShell
                                tooltip: root.compactShell
                                         ? qsTr("Expand app shell around player (P)")
                                         : qsTr("Toggle floating PiP window (P)")
                                onClicked: root.toggleCompactShellRequested()
                            }

                            IconButton {
                                objectName: "playerFullscreenBtn"
                                iconName: "fullscreen"
                                iconSize: 13
                                buttonSize: 28
                                circular: true
                                tooltip: qsTr("Toggle fullscreen (F)")
                                onClicked: root.toggleFullscreenRequested()
                            }
                        }
                    }
                }
            }

            // Top-layer non-blocking hover tracker (z: 50): placed AFTER all child MouseAreas &
            // buttons so Qt 6 QQuickDeliveryAgent ALWAYS delivers hover enter/move/exit here FIRST,
            // while blocking: false lets every child control receive its own hover & clicks cleanly!
            Item {
                id: playerHoverOverlay
                anchors.fill: parent
                z: 50

                HoverHandler {
                    id: tvHover
                    blocking: false
                    onHoveredChanged: {
                        playerBezel.pointerInside = hovered
                        if (hovered) {
                            playerHoverGrace.stop()
                            playerBezel.compactMotionActive = true
                            if (root.compactShell || root.videoInHome)
                                playerIdleTimer.restart()
                        } else {
                            playerIdleTimer.stop()
                            playerBezel.compactMotionActive = false
                            playerHoverGrace.restart()
                        }
                    }
                    onPointChanged: {
                        // Wayland/Hyprland safeguard: wake immediately on first pixel of motion
                        // inside bounds even if HoverEnter was dropped across a resize/collapse transition!
                        const p = point.position
                        if (!hovered && (p.x <= 0 || p.y <= 0 || p.x >= playerHoverOverlay.width || p.y >= playerHoverOverlay.height))
                            return
                        playerBezel.pointerInside = true
                        playerBezel.compactMotionActive = true
                        playerHoverGrace.stop()
                        if (root.compactShell || root.videoInHome)
                            playerIdleTimer.restart()
                    }
                }
            }
        }
    }

    // Full App stage click / double-click surface (Minimal/Fullscreen uses MinimalStageOverlay).
    MouseArea {
        anchors.fill: root.videoInHome ? videoFrame : parent
        z: 7
        enabled: backend.playbackRequested && !root.inlinePlayerControls && root.fullAppChromeActive && !root.compactShell
        acceptedButtons: Qt.LeftButton
        onClicked: root.stageClicked()
        onDoubleClicked: root.stageDoubleClicked()
    }

    // Layer 3: Single Unified Home Canvas (strictly gated off during active playback, Minimal, Fullscreen, or PiP).
    Flickable {
        id: heroOverlay
        anchors.fill: parent
        z: 5
        opacity: (!backend.playbackRequested && !root.minimalMode && !root.fullscreenMode && !root.compactShell) ? 1.0 : 0.0
        visible: opacity > 0.01
        Behavior on opacity { NumberAnimation { duration: Tokens.durationFast; easing.type: Easing.OutCubic } }
        readonly property int safeMargin: width < 300 ? 12 : (width < 520 ? 18 : 28)
        contentWidth: heroOverlay.width
        contentHeight: root.videoInHome
                       ? heroOverlay.height
                       : Math.max(heroOverlay.height, heroCol.implicitHeight + safeMargin * 2 + 24)
        clip: true
        boundsBehavior: Flickable.StopAtBounds
        interactive: !root.videoInHome && contentHeight > height + 2

        ColumnLayout {
            id: heroCol
            objectName: "heroCol"
            x: Math.max(0, (heroOverlay.width - width) / 2)
            y: {
                if (root.videoInHome)
                    return Math.max(root.tvY + root.tvH + 14, heroOverlay.height - implicitHeight - (root.tightTile ? 14 : 24))
                const topFloor = root.fullAppChromeActive ? 18 : 72
                return root.tightTile
                       ? topFloor
                       : Math.max(topFloor, heroOverlay.height - implicitHeight - (root.portraitLike ? 24 : 36))
            }
            width: Math.max(0, Math.min(Tokens.px(940), heroOverlay.width - heroOverlay.safeMargin * 2))
            spacing: root.videoInHome ? (root.tightTile ? 8 : 12) : (root.tightTile ? Tokens.spaceMd : Tokens.spaceLg)
            LayoutMirroring.enabled: root.rightToLeft
            LayoutMirroring.childrenInherit: true

            // Minimal floating TV brand & live status eyebrow
            Flow {
                Layout.fillWidth: true
                spacing: Tokens.spaceSm

                Item {
                    implicitWidth: Math.min(heroCol.width, Tokens.px(root.videoInHome ? 132 : 168))
                    implicitHeight: Tokens.px(root.videoInHome ? 23 : 29)

                    Image {
                        id: aimvcMarkImg
                        anchors.fill: parent
                        source: skin.brandMarkUrl
                        sourceSize.width: 544
                        sourceSize.height: 88
                        fillMode: Image.PreserveAspectFit
                        smooth: true
                        visible: !theme.light
                    }

                    MultiEffect {
                        anchors.fill: parent
                        source: aimvcMarkImg
                        visible: theme.light
                        colorization: 1.0
                        colorizationColor: theme.foreground
                    }
                }

                PillBadge {
                    visible: (!root.videoInHome && backend.liveOnAir) || (root.videoInHome && backend.currentLive)
                    text: root.videoInHome ? qsTr("NOW PLAYING · LIVE") : qsTr("NOW STREAMING")
                    variant: "live"
                    maxWidth: heroCol.width
                    pulsing: root.videoInHome ? root.isPlaying : backend.liveOnAir
                }
            }

            // Editorial TV headline — shown when idle; gives center stage to the floating
            // Lunar Cinema Player over the full-screen Astronaut once playback begins.
            ColumnLayout {
                visible: !root.videoInHome
                Layout.fillWidth: true
                spacing: root.tightTile ? 6 : 10

                Text {
                    objectName: "heroStageHeadline"
                    Layout.fillWidth: true
                    text: skin.heroHeadline.toUpperCase()
                    font.family: skin.displayFamily
                    font.pixelSize: Math.round(Math.max(heroCol.width < 240 ? 18 : 28,
                                                        Math.min(58, heroCol.width * (heroCol.width < 240 ? 0.11 : (root.portraitLike ? 0.090 : 0.062))))
                                               * Math.min(1.22, Tokens.uiScale))
                    font.weight: Font.ExtraBold
                    font.letterSpacing: heroCol.width < 240 ? -0.6 : -1.4
                    lineHeight: 0.94
                    color: theme.foreground
                    wrapMode: Text.Wrap
                }

                Text {
                    Layout.fillWidth: true
                    Layout.maximumWidth: Tokens.px(640)
                    readonly property bool hasRealShow: backend.liveShowTitle.length > 0
                                                        && !/^test(\b|\s|[-—])/i.test(backend.liveShowTitle.trim())
                    textFormat: Text.PlainText
                    text: hasRealShow
                              ? (qsTr("ON AIR · ") + backend.liveShowTitle)
                              : (skin.heroTagline.length > 0 ? skin.heroTagline : qsTr("24/7 independent AI music videos, curated live around the clock."))
                    font.family: Tokens.sansFamily
                    font.pixelSize: root.tightTile ? Tokens.fontBody : Tokens.fontSubtitle
                    font.weight: hasRealShow ? Font.Medium : Font.Light
                    color: theme.foreground
                    wrapMode: Text.Wrap
                    maximumLineCount: 2
                    elide: Text.ElideRight
                }

                Text {
                    visible: backend.liveTrackTitle.length > 0
                             && (backend.liveTrackTitle !== backend.liveShowTitle || backend.liveTrackCreator.length > 0)
                    Layout.fillWidth: true
                    Layout.maximumWidth: Tokens.px(640)
                    textFormat: Text.PlainText
                    text: "♫  " + backend.liveTrackTitle
                          + (backend.liveTrackCreator.length > 0 ? ("  ·  " + backend.liveTrackCreator) : "")
                    font.family: Tokens.sansFamily
                    font.pixelSize: Tokens.fontBodySmall
                    font.weight: Font.Light
                    color: theme.secondaryText
                    elide: Text.ElideRight
                }

                Rectangle {
                    visible: backend.liveProgress > 0.01
                    Layout.fillWidth: true
                    Layout.maximumWidth: Tokens.px(420)
                    Layout.topMargin: 2
                    implicitHeight: 2
                    radius: 1
                    color: theme.hairline

                    Rectangle {
                        width: parent.width * backend.liveProgress
                        height: parent.height
                        radius: 1
                        color: theme.accent
                    }
                }
            }

            // Touch & mouse friendly floating Liquid Glass action pills (clean, zero keycap clutter)
            Flow {
                Layout.fillWidth: true
                spacing: Tokens.spaceSm

                ActionButton {
                    objectName: "heroWatchButton"
                    visible: !root.videoInHome
                    variant: "primary"
                    iconName: "play"
                    text: skin.defaultChannelId === "mvc-live" ? qsTr("Watch Live") : qsTr("Play Featured")
                    enabled: backend.totalChannelCount > 0
                    onClicked: root.watchFirstRequested()
                }

                ActionButton {
                    objectName: "homeMinimizeUiBtn"
                    visible: root.videoInHome
                    variant: "primary"
                    iconName: "minimize"
                    text: qsTr("Minimize UI")
                    onClicked: root.toggleCompactShellRequested()
                }

                ActionButton {
                    variant: "subtle"
                    iconName: "guide"
                    text: qsTr("Channels")
                    onClicked: root.openGuideRequested()
                }

                ActionButton {
                    variant: "subtle"
                    iconName: "bot"
                    text: qsTr("Ask Bezz")
                    onClicked: root.openBezzRequested()
                }

                ActionButton {
                    variant: "subtle"
                    iconName: "cast"
                    text: qsTr("Cast")
                    onClicked: root.openCastRequested()
                }

                ActionButton {
                    objectName: "homeShareVideoBtn"
                    variant: "subtle"
                    iconName: "upload"
                    text: qsTr("Share Video")
                    onClicked: root.openShareVideoRequested()
                }

                IconButton {
                    objectName: "homeStopPlaybackBtn"
                    visible: root.videoInHome
                    iconName: "close"
                    iconSize: 14
                    buttonSize: 38
                    circular: true
                    tooltip: qsTr("Stop background playback")
                    onClicked: backend.stopPlayback()
                }
            }

            // Bottom contextual floating channel & archive strip
            ColumnLayout {
                Layout.fillWidth: true
                Layout.topMargin: root.tightTile ? 0 : Tokens.spaceXs
                spacing: Tokens.spaceSm
                visible: backend.totalChannelCount > 1 && !(root.videoInHome && root.tightTile)

                GridLayout {
                    Layout.fillWidth: true
                    columns: heroCol.width < 520 ? 1 : (heroCol.width < 760 ? 2 : 3)
                    columnSpacing: Tokens.spaceMd
                    rowSpacing: Tokens.spaceSm

                    Repeater {
                        model: Math.min(root.videoInHome && root.portraitLike ? 2 : 3, backend.totalChannelCount)

                        Rectangle {
                            required property int index
                            readonly property var ch: backend.channels[index]
                            readonly property bool isActiveCh: root.videoInHome && ch.id === backend.currentChannelId

                            Layout.fillWidth: true
                            implicitHeight: Tokens.px(root.videoInHome ? 58 : 68)
                            radius: theme.controlRadius > 0 ? theme.controlRadius : 10
                            color: cardMouse.containsMouse ? theme.surfaceRaised : theme.glassFill
                            border.width: isActiveCh ? 1.5 : 1
                            border.color: (cardMouse.containsMouse || isActiveCh) ? theme.accentGlow : theme.hairline
                            scale: cardMouse.pressed ? 0.98 : (cardMouse.containsMouse ? 1.012 : 1.0)

                            Behavior on color { ColorAnimation { duration: Tokens.durationMicro } }
                            Behavior on border.color { ColorAnimation { duration: Tokens.durationMicro } }
                            Behavior on scale { NumberAnimation { duration: Tokens.durationFast; easing.type: Easing.OutCubic } }

                            MouseArea {
                                id: cardMouse
                                anchors.fill: parent
                                hoverEnabled: true
                                cursorShape: Qt.PointingHandCursor
                                onClicked: root.tuneIndexRequested(index)
                                onDoubleClicked: {
                                    if (ch.kind === "smart")
                                        root.editPlaylistRequested(ch.id)
                                }
                            }

                            RowLayout {
                                anchors.fill: parent
                                anchors.margins: Tokens.spaceMd
                                spacing: Tokens.spaceSm

                                Rectangle {
                                    implicitWidth: Tokens.px(34)
                                    implicitHeight: Tokens.px(34)
                                    radius: theme.controlRadius > 0 ? theme.controlRadius : 8
                                    color: (ch.live || isActiveCh) ? theme.accentSoft : theme.surface2

                                    Icon {
                                        anchors.centerIn: parent
                                        name: ch.live ? "radio" : (ch.kind === "smart" ? "layers" : "film")
                                        size: Tokens.px(16)
                                        color: (ch.live || isActiveCh) ? theme.accent : theme.secondaryText
                                    }
                                }

                                ColumnLayout {
                                    Layout.fillWidth: true
                                    spacing: 2

                                    Text {
                                        Layout.fillWidth: true
                                        textFormat: Text.PlainText
                                        text: ch.title
                                        font.family: Tokens.sansFamily
                                        font.pixelSize: Tokens.fontBody
                                        font.weight: Font.DemiBold
                                        color: theme.foreground
                                        elide: Text.ElideRight
                                    }

                                    Text {
                                        Layout.fillWidth: true
                                        textFormat: Text.PlainText
                                        text: ch.subtitle.length > 0 ? ch.subtitle : ch.category
                                        font.family: Tokens.sansFamily
                                        font.pixelSize: Tokens.fontCaption
                                        color: theme.mutedText
                                        elide: Text.ElideRight
                                    }
                                }
                            }
                        }
                    }
                }
            }
        }
    }

    // Subtle Broadcast Bumper Chyron (strictly gated off in Full App Mode, where TopChromeBar shows buffering cleanly).
    GlassPanel {
        id: bumperChyron
        objectName: "prerollBumperChyron"
        anchors.left: (root.videoInHome ? videoFrame : parent).left
        anchors.bottom: (root.videoInHome ? videoFrame : parent).bottom
        anchors.leftMargin: 12
        anchors.bottomMargin: root.videoInHome ? 52 : 22
        z: 10
        visible: !root.fullAppChromeActive && (root.showPrerollLoop || backend.loading || root.isBuffering) && backend.errorText.length === 0
        implicitWidth: Math.min(loadingRow.implicitWidth + 28, (root.videoInHome ? videoFrame.width : parent.width) - 24)
        implicitHeight: Tokens.px(36)
        fillColor: theme.glassFillStrong
        borderColor: theme.accentGlow
        cornerRadius: 18

        RowLayout {
            id: loadingRow
            anchors.centerIn: parent
            spacing: 8

            // Reusable Teenage Engineering 3-bar VJ equalizer (zero static spinners!)
            AnimatedEq {
                Layout.alignment: Qt.AlignVCenter
                running: bumperChyron.visible
                barWidth: 2.5
                barColor: theme.accent
            }

            Text {
                Layout.maximumWidth: Math.max(120, (root.videoInHome ? videoFrame.width : root.width) - 92)
                textFormat: Text.PlainText
                text: {
                    const caption = backend.currentPrerollCaption
                    if (backend.loading) {
                        const st = backend.statusText.length > 0 ? backend.statusText : qsTr("Connecting to channel...")
                        return caption.length > 0 ? (caption + " · " + st) : st
                    }
                    if (root.isBuffering) {
                        const pct = Math.round(backend.bufferProgress * 100)
                        const buf = pct > 0 && pct < 100 ? qsTr("Buffering %1%...").arg(pct) : qsTr("Buffering stream...")
                        return caption.length > 0 ? (caption + " · " + buf) : buf
                    }
                    return caption.length > 0 ? caption : qsTr("Tuning broadcast...")
                }
                font.family: Tokens.sansFamily
                font.pixelSize: Tokens.fontCaption
                font.weight: Font.Medium
                color: theme.foreground
                elide: Text.ElideRight
            }
        }

        MouseArea {
            anchors.fill: parent
            cursorShape: Qt.PointingHandCursor
            onClicked: backend.nextPreroll("")
        }
    }

    // Playback / session error overlay (cleanly centered inside the floating player!)
    GlassPanel {
        anchors.centerIn: root.videoInHome ? videoFrame : parent
        z: 11
        visible: backend.errorText.length > 0
        width: Math.min(Tokens.px(420), (root.videoInHome ? videoFrame.width : parent.width) - 24)
        implicitHeight: errCol.implicitHeight + 36
        fillColor: theme.glassFillStrong
        borderColor: Qt.rgba(theme.liveColor.r, theme.liveColor.g, theme.liveColor.b, 0.55)
        cornerRadius: theme.cardRadius > 0 ? theme.cardRadius : 14

        ColumnLayout {
            id: errCol
            anchors.fill: parent
            anchors.margins: Tokens.spaceLg
            spacing: Tokens.spaceSm

            RowLayout {
                spacing: Tokens.spaceSm
                Icon {
                    name: "alert"
                    size: 18
                    color: theme.liveColor
                }
                Text {
                    text: qsTr("Stream unavailable")
                    font.family: Tokens.sansFamily
                    font.pixelSize: Tokens.fontSubtitle
                    font.weight: Font.DemiBold
                    color: theme.foreground
                }
            }

            Text {
                Layout.fillWidth: true
                textFormat: Text.PlainText
                text: backend.errorText
                font.family: Tokens.sansFamily
                font.pixelSize: Tokens.fontBodySmall
                color: theme.secondaryText
                wrapMode: Text.Wrap
            }

            Flow {
                Layout.fillWidth: true
                Layout.topMargin: Tokens.spaceXs
                spacing: Tokens.spaceSm

                ActionButton {
                    variant: "primary"
                    iconName: "refresh"
                    text: qsTr("Retry")
                    onClicked: backend.reloadCurrent()
                }

                ActionButton {
                    visible: backend.currentIsSmart
                    variant: "subtle"
                    iconName: "skip-forward"
                    text: qsTr("Skip track")
                    onClicked: backend.skipSmartTrack()
                }

                ActionButton {
                    variant: "subtle"
                    iconName: "settings"
                    text: qsTr("Channel settings")
                    onClicked: root.openSettingsRequested()
                }
            }
        }
    }
}
