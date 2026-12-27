#include "agent/bezz_controller.h"

#include <QCoreApplication>
#include <QDateTime>
#include <QDir>
#include <QFileInfo>
#include <QFutureWatcher>
#include <QPromise>
#include <QThreadPool>
#include <QJsonDocument>
#include <QPointer>
#include <QQuickWindow>
#include <QRegularExpression>
#include <QThread>
#include <atomic>
#include <openssl/crypto.h>
#include <unistd.h>

#include "backend.h"
#include "cast/cast_manager.h"
#include "linked_playlist_manager.h"
#include "local_vault_manager.h"
#include "daemon/rocks_daemon.h"
#include "omarchy_kit/agent_mesh/agents_dir_projection.hpp"
#include "omarchy_kit/agent_mesh/mesh_client.hpp"
#include "omarchy_kit/agent_mesh/privacy_shield_lock.hpp"
#include "omarchy_kit/core/fs_util.hpp"
#include "omarchy_kit/core/privacy_redactor.hpp"
#include "omarchy_kit/core/unix_json_rpc_transport.hpp"
#include "omarchy_kit/crypto/jcs_canonicalizer.hpp"
#include "omarchy_kit/crypto/delegation_chain_verifier.hpp"
#include "omarchy_kit/crypto/media_companion_wire.hpp"
#include "omarchy_kit/crypto/pqc_primitives.hpp"
#include "platform/fs_util.h"
#include "platform/skin_manager.h"
#include "playlist_codec.h"

namespace {

// Socket calls are bounded and use value captures only. The watcher is owned
// by the controller, so destroying the UI disconnects pending completions.
template<typename Work, typename Finish>
void runGateRpc(QObject *owner, Work work, Finish finish) {
    auto *watcher = new QFutureWatcher<QJsonObject>(owner);
    QObject::connect(watcher, &QFutureWatcher<QJsonObject>::finished, owner, [watcher, finish] {
        watcher->deleteLater();
        finish(watcher->result());
    });
    QPromise<QJsonObject> promise;
    watcher->setFuture(promise.future());
    QThreadPool::globalInstance()->start([promise = std::move(promise), work]() mutable {
        promise.start();
        promise.addResult(work());
        promise.finish();
    });
}

QString defaultDataDir() {
    return omarchy::fs::xdgDataDir(AppIdentity{}.appId);
}

bool isSafeAgentMediaUrl(const QString &url, const ConnectorManager *connectors) {
    const QString u = url.trimmed();
    if (u.isEmpty())
        return false;
    if (PlaylistCodec::isSafeExternalUrl(u, /*allowLocalFiles=*/false))
        return true;
    return connectors
           && ConnectorManager::isSafeLocalMediaUrl(u, connectors->localMediaDir(), connectors->localMediaEnabled());
}

bool sanitizeAgentMediaItem(MediaItem *item, const ConnectorManager *connectors) {
    if (!item)
        return false;
    item->sourceUri = item->sourceUri.trimmed();
    item->playableUrl = item->playableUrl.trimmed();
    item->thumbnailUrl = item->thumbnailUrl.trimmed();
    if (!isSafeAgentMediaUrl(item->sourceUri, connectors))
        return false;
    if (!item->playableUrl.isEmpty() && !isSafeAgentMediaUrl(item->playableUrl, connectors))
        return false;
    if (!item->thumbnailUrl.isEmpty() && !PlaylistCodec::isSafeExternalUrl(item->thumbnailUrl, false))
        item->thumbnailUrl.clear();
    return true;
}

QString extractSearchQuery(const QString &rawPrompt) {
    QString s = rawPrompt.trimmed();
    static const QRegularExpression prefixRe(
        QStringLiteral(R"(^(?:hey\s+bezz[,\s]*|bezz[,\s]*|please\s+|can you\s+)?(?:build(?:\s+me)?|create|make|curate|find(?:\s+me)?|search(?:\s+for)?|watch|play|queue(?:\s+up)?|give me)\s+(?:a\s+|an\s+|some\s+|me\s+)?(?:smart\s+channel\s+(?:of|about|for|with)\s+|channel\s+(?:of|about|for|with)\s+|playlist\s+(?:of|about|for|with)\s+|videos?\s+(?:of|about|for|on)\s+)?)"
                       ),
        QRegularExpression::CaseInsensitiveOption);
    s.remove(prefixRe);
    static const QRegularExpression suffixRe(
        QStringLiteral(R"(\s+(?:smart\s+channel|channel|playlist|from youtube|on youtube|from archive\.org|on internet archive)$)"),
        QRegularExpression::CaseInsensitiveOption);
    s.remove(suffixRe);
    s = s.trimmed();
    return s.isEmpty() ? rawPrompt.trimmed() : s;
}

QStringList detectRequestedConnectors(const QString &prompt) {
    const QString low = prompt.toLower();
    QStringList out;
    if (low.contains(QStringLiteral("youtube")) || low.contains(QStringLiteral("yt")))
        out << QStringLiteral("youtube");
    if (low.contains(QStringLiteral("peertube")) || low.contains(QStringLiteral("fediverse"))
        || low.contains(QStringLiteral("sepiasearch")))
        out << QStringLiteral("peertube");
    if (low.contains(QStringLiteral("archive")) || low.contains(QStringLiteral("public domain"))
        || low.contains(QStringLiteral("classic")) || low.contains(QStringLiteral("retro")))
        out << QStringLiteral("archive");
    if (low.contains(QStringLiteral("nasa")) || low.contains(QStringLiteral("apollo"))
        || low.contains(QStringLiteral("spacewalk")) || low.contains(QStringLiteral("james webb")))
        out << QStringLiteral("nasa");
    if (low.contains(QStringLiteral("ccc")) || low.contains(QStringLiteral("chaos"))
        || low.contains(QStringLiteral("conference")) || low.contains(QStringLiteral("linux talk")))
        out << QStringLiteral("ccc");
    if (low.contains(QStringLiteral("iptv")) || low.contains(QStringLiteral("live tv"))
        || low.contains(QStringLiteral("free tv")) || low.contains(QStringLiteral("news channel")))
        out << QStringLiteral("iptv_org");
    if (low.contains(QStringLiteral("local")) || low.contains(QStringLiteral("my videos")))
        out << QStringLiteral("local");
    return out;
}

} // namespace

BezzController::BezzController(Backend *backend, const QString &stateDir, const QString &dataDir, bool mockHost,
                               bool startServer, const QString &omarchyDefaultsDir, QObject *parent)
    : QObject(parent),
      m_backend(backend),
      m_stateDir(stateDir.isEmpty() ? omarchy::fs::xdgStateDir(AppIdentity{}.appId) : stateDir),
      m_dataDir(dataDir.isEmpty() ? defaultDataDir() : dataDir),
      m_mockHost(mockHost),
      m_startServer(startServer),
      m_osAgentWatcher(omarchyDefaultsDir),
      m_consentStore(backend ? backend->configDir() : QDir::tempPath()),
      m_mcp(m_identity, m_stateDir, m_dataDir),
      m_acp(m_identity, this),
      m_cli(m_identity) {
    const bool effectiveMock = m_mockHost || m_identity.readEnvVar(m_identity.envMockVar) == QLatin1String("1");
    const QString envRuntime = m_identity.readEnv(QStringLiteral("RUNTIME_DIR"));
    m_runtimeDir = !envRuntime.isEmpty()
                       ? envRuntime
                       : (effectiveMock ? (m_stateDir + QStringLiteral("/runtime"))
                                        : OmarchyKit::Core::FsUtil::xdgRuntimeDir(m_identity.appId));
    const QString envAgents = m_identity.readEnv(QStringLiteral("AGENTS_DIR"));
    m_agentsDir = !envAgents.isEmpty()
                      ? envAgents
                      : (effectiveMock ? (m_stateDir + QStringLiteral("/agents.d"))
                                       : OmarchyKit::AgentMesh::AgentsDirProjection::defaultAgentsDir());
    const QString envLock = m_identity.readEnv(QStringLiteral("PRIVACY_LOCK_DIR"));
    m_lockDir = !envLock.isEmpty()
                    ? envLock
                    : (effectiveMock ? (m_stateDir + QStringLiteral("/privacy-shield.d"))
                                     : OmarchyKit::AgentMesh::PrivacyShieldLock::defaultLockDir());
    const QString envMeshSock = qEnvironmentVariable("OMARCHY_MESH_SOCK").trimmed();
    m_meshSocketPath = !envMeshSock.isEmpty()
                           ? envMeshSock
                           : (effectiveMock ? QString() : OmarchyKit::AgentMesh::MeshClient::resolveSocketPath());

    m_consent = m_consentStore.read();
    m_drivingMode = m_consent.defaultMode;
    if (m_mockHost) {
        m_hostInfo = OmarchyHostProbe::probe(m_identity, true);
    } else if (!m_osAgentWatcher.defaultAgent().isEmpty()) {
        m_hostInfo.defaultAgent = m_osAgentWatcher.defaultAgent();
        m_hostInfo.defaultLocalModel = m_osAgentWatcher.defaultLocalModel();
    }

    initTrustAndDaemonSubsystem();

    m_mcp.setTools(mcpToolSpecs());
    m_mcp.setAsyncToolHandler(
        [this](const QString &name, const QJsonObject &args, McpLoopbackServer::ToolResponder respond) {
            invokeMcpToolAsync(name, args, std::move(respond));
        });
    connect(&m_mcp, &McpLoopbackServer::exceptionGateTriggered, this,
            [this](const QString &challengeId, const QString &toolName, const QJsonObject &args) {
                queueExceptionGateFromActionGate(challengeId, toolName, args);
            });
    connect(&m_mcp, &McpLoopbackServer::elicitationTriggered, this, [this](const QJsonObject &elicObj) {
        m_pendingElicitation = elicObj.toVariantMap();
        emit pendingElicitationChanged();
    });

    {
        bool okMs = false;
        const int envMs = qEnvironmentVariableIntValue("OMARCHY_ROCKS_MESH_POLL_MS", &okMs);
        m_meshPollTimer.setInterval(okMs ? qBound(200, envMs, 60000) : 3000);
    }
    connect(&m_meshPollTimer, &QTimer::timeout, this, [this] {
        if (m_daemonExternal
            || (!m_meshSocketPath.isEmpty() && QFileInfo::exists(m_meshSocketPath))
            || (!m_lockDir.isEmpty() && QFileInfo::exists(m_lockDir))) {
            refreshTrustState();
            if (!m_meshSocketPath.isEmpty() && QFileInfo::exists(m_meshSocketPath)
                && (m_vault || m_linkedPlaylists)) {
                (void)processMeshVaultInbox();
            }
        }
    });
    if (!m_mockHost)
        m_meshPollTimer.start();

    // Live OS default agent watcher (~/.config/omarchy/defaults/agent).
    connect(&m_osAgentWatcher, &OmarchyAgentWatcher::changed, this, [this] {
        if (!m_osAgentWatcher.defaultAgent().isEmpty())
            m_hostInfo.defaultAgent = m_osAgentWatcher.defaultAgent();
        m_hostInfo.defaultLocalModel = m_osAgentWatcher.defaultLocalModel();
        emit hostChanged();
        emit agentSelectionChanged();
        if (m_agentRequested && preferredHarness() == QStringLiteral("auto"))
            connectSelectedTransport();
    });

    // A tool may already have run. An interrupted turn cannot be retried locally.
    const auto interruptAcpTurn = [this](const QString &reason) {
        if (!m_acpTurnActive)
            return;
        resetActiveTurnState();
        appendChat(QStringLiteral("system"), reason == QLatin1String("cancelled")
                       ? tr("OS agent request cancelled.")
                       : tr("OS agent request interrupted. Check the result before trying again."));
    };
    connect(&m_acp, &AcpClient::promptInterrupted, this, interruptAcpTurn);
    connect(&m_acp, &AcpClient::promptFailed, this, [interruptAcpTurn] {
        interruptAcpTurn(QStringLiteral("interrupted"));
    });
    connect(&m_acp, &AcpClient::connectedChanged, this, [this, interruptAcpTurn] {
        if (!m_acp.isConnected())
            interruptAcpTurn(QStringLiteral("interrupted"));
        emit statusChanged();
        emit agentSelectionChanged();
    });
    connect(&m_acp, &AcpClient::chunkReceived, this, [this](const QString &delta) {
        if (!m_acpTurnActive)
            return;
        m_streamingText += delta;
        emit chatChanged();
    });
    connect(&m_acp, &AcpClient::toolCallStarted, this, [this](const QString &toolTitle) {
        if (!m_acpTurnActive)
            return;
        m_activeToolLabel = toolTitle;
        emit chatChanged();
    });
    connect(&m_acp, &AcpClient::promptCompleted, this, [this](const QString &fullText) {
        if (!m_acpTurnActive)
            return;
        QString text = fullText.isEmpty() ? m_streamingText.trimmed() : fullText.trimmed();
        const QVariantMap card = m_turnPendingCard;
        resetActiveTurnState();
        if (text.isEmpty() && !card.isEmpty())
            text = tr("Queued up \"%1\" for your archive — hit Watch or open it in Playlist Studio.").arg(card.value(QStringLiteral("title")).toString());
        if (!text.isEmpty())
            appendChat(QStringLiteral("bezz"), text, card);
    });

    connect(&m_cli, &HeadlessCliClient::completed, this, [this](const QString &fullText) {
        m_busy = false;
        m_cliPrompt.clear();
        const QVariantMap card = m_turnPendingCard;
        m_turnPendingCard.clear();
        m_activeToolLabel.clear();
        QString text = fullText.trimmed();
        if (text.isEmpty() && !card.isEmpty())
            text = tr("Queued up \"%1\" for your archive — hit Watch or open it in Playlist Studio.").arg(card.value(QStringLiteral("title")).toString());
        if (!text.isEmpty())
            appendChat(QStringLiteral("bezz"), text, card);
        emit chatChanged();
    });
    connect(&m_cli, &HeadlessCliClient::failed, this, [this](const QString &error) {
        m_busy = false;
        const QString fallback = m_cliPrompt;
        m_cliPrompt.clear();
        m_turnPendingCard.clear();
        m_activeToolLabel.clear();
        appendChat(QStringLiteral("system"), tr("OS agent unavailable (%1). Switched to local curator.").arg(error));
        emit chatChanged();
        if (!fallback.isEmpty())
            runLocalCurator(fallback);
    });

    if (m_backend) {
        connect(m_backend, &Backend::operatorManualAction, this, [this] {
            if (m_agentActedRecently && !m_wheelHeld) {
                m_wheelHeld = true;
                m_agentActedRecently = false;
                emit modeChanged();
            }
        });
    }

    appendChat(QStringLiteral("bezz"),
               tr("Yo! I'm **Bezz** — tell me a vibe, artist, or playlist to dig up, play, or remix."));

    m_probeLifecycle = std::make_shared<ProbeLifecycle>();
    m_probeLifecycle->owner = this;

    // Defer read-only OS host probing off the critical startup GUI path so the main window
    // renders and tunes into live video immediately. All consent/MCP mutations remain strictly
    // serialized on the GUI thread after verifying current consent state.
    if (!m_mockHost) {
        const AppIdentity identityCopy = m_identity;
        const int gen = ++m_hostGen;
        const auto lifecycle = m_probeLifecycle;
        QThread *probeThread = QThread::create([lifecycle, identityCopy, gen] {
            const OmarchyHostInfo probed = OmarchyHostProbe::probe(identityCopy, false);
            std::lock_guard<std::mutex> lock(lifecycle->mu);
            if (lifecycle->destroyed || !lifecycle->owner)
                return;
            BezzController *owner = lifecycle->owner;
            QMetaObject::invokeMethod(
                owner,
                [lifecycle, owner, probed, gen] {
                    {
                        std::lock_guard<std::mutex> innerLock(lifecycle->mu);
                        if (lifecycle->destroyed || lifecycle->owner != owner)
                            return;
                    }
                    if (gen != owner->m_hostGen)
                        return;
                    owner->m_hostInfo = probed;
                    if (!owner->m_osAgentWatcher.defaultAgent().isEmpty())
                        owner->m_hostInfo.defaultAgent = owner->m_osAgentWatcher.defaultAgent();
                    owner->refreshConsent();
                    if (owner->m_hostInfo.mcpCliAvailable && owner->m_consent.isGranted()
                        && owner->m_consent.scopeExternalMcpRegister) {
                        const bool serverRenamed = !owner->m_consent.mcpServerName.isEmpty()
                                                   && owner->m_consent.mcpServerName != owner->m_identity.mcpServerName;
                        const bool needsRegister = !owner->m_hostInfo.mcpRegistered || serverRenamed;
                        bool ok = owner->m_hostInfo.mcpRegistered;
                        if (needsRegister) {
                            const auto reg = OmarchyHostProbe::registerMcpServer(
                                QCoreApplication::applicationFilePath(), owner->m_identity, false);
                            if (!owner->refreshConsent())
                                return;
                            ok = reg.first;
                        }
                        if (ok && (needsRegister || owner->m_hostInfo.legacyMcpRegistered)) {
                            QStringList staleNames;
                            if (serverRenamed)
                                staleNames.append(owner->m_consent.mcpServerName);
                            if (!owner->m_hostInfo.legacyMcpServerName.isEmpty()
                                && !staleNames.contains(owner->m_hostInfo.legacyMcpServerName)) {
                                staleNames.append(owner->m_hostInfo.legacyMcpServerName);
                            }
                            if (owner->m_identity.mcpServerName != QStringLiteral("aimvc")
                                && !staleNames.contains(QStringLiteral("aimvc"))) {
                                staleNames.append(QStringLiteral("aimvc"));
                            }
                            for (const QString &stale : staleNames)
                                OmarchyHostProbe::unregisterStaleMcpServer(stale, false, /*allowCanonicalSelfMatch=*/true);
                            owner->m_hostInfo.mcpRegistered = true;
                            owner->m_hostInfo.legacyMcpRegistered = false;
                            owner->m_hostInfo.legacyMcpServerName.clear();
                            if (!owner->refreshConsent())
                                return;
                            owner->m_consent.mcpServerName = owner->m_identity.mcpServerName;
                            owner->m_consent.mcpRegistered = true;
                            if (owner->acceptSavedGrant(owner->m_consentStore.write(owner->m_consent)))
                                emit owner->consentChanged();
                        }
                    }
                    emit owner->hostChanged();
                    emit owner->agentSelectionChanged();
                    if (owner->m_agentRequested && owner->m_consent.isGranted()
                        && owner->m_consent.scopeOsAgentAcp && !owner->m_acp.isConnected()) {
                        owner->connectSelectedTransport();
                    }
                },
                Qt::QueuedConnection);
        });
        m_probeThread = probeThread;
        connect(probeThread, &QThread::finished, probeThread, &QObject::deleteLater);
        probeThread->start();
    }
}

BezzController::~BezzController() {
    QObject::disconnect(&m_acp, nullptr, this, nullptr);
    m_meshPollTimer.stop();
    QObject::disconnect(m_trustedWindowVisibleConn);
    QObject::disconnect(m_trustedWindowActiveConn);
    unregisterActiveDoor();
    if (m_probeLifecycle) {
        std::lock_guard<std::mutex> lock(m_probeLifecycle->mu);
        m_probeLifecycle->destroyed = true;
        m_probeLifecycle->owner = nullptr;
    }
    if (m_probeThread) {
        m_probeThread->requestInterruption();
        if (m_probeThread->isRunning())
            m_probeThread->wait(4000);
    }
    m_mcp.stop();
    m_mcp.setStore(nullptr);
    m_mcp.setActionGate(nullptr);
    m_daemon.reset();
    m_localActionGate.reset();
    m_localGrantStore.reset();
    m_localSigner.reset();
    m_localIdentity.reset();
    m_localStore.close();
}

void BezzController::setCastManager(CastManager *castManager) {
    m_cast = castManager;
}

void BezzController::setVaultManager(LocalVaultManager *vaultManager) {
    m_vault = vaultManager;
}

void BezzController::setLinkedPlaylistManager(LinkedPlaylistManager *linkedPlaylistManager) {
    m_linkedPlaylists = linkedPlaylistManager;
}

void BezzController::setSkinManager(SkinManager *skinManager) {
    m_skin = skinManager;
}

QString BezzController::deriveSmartChannelTitle(const QString &prompt) {
    QString q = extractSearchQuery(prompt);
    if (q.isEmpty())
        return QStringLiteral("Bezz Mix");
    QStringList words = q.split(QRegularExpression(QStringLiteral("\\s+")), Qt::SkipEmptyParts);
    for (QString &w : words) {
        if (!w.isEmpty())
            w[0] = w[0].toUpper();
    }
    QString title = words.mid(0, 5).join(QLatin1Char(' '));
    if (title.size() > 38)
        title = title.left(38).trimmed();
    return title;
}

QString BezzController::formatBezzRichText(const QString &raw) {
    const QString trimmed = raw.trimmed();
    if (trimmed.isEmpty())
        return {};

    QString escaped = trimmed.toHtmlEscaped();
    escaped.replace(QStringLiteral("\r\n"), QStringLiteral("\n"));
    escaped.replace(QLatin1Char('\r'), QLatin1Char('\n'));

    static const QRegularExpression headingRe(QStringLiteral(R"(^#{1,4}\s+(.+)$)"));
    static const QRegularExpression bulletRe(QStringLiteral(R"(^\s*[\-\*]\s+(.+)$)"));
    static const QRegularExpression orderedRe(QStringLiteral(R"(^\s*(\d+)\.\s+(.+)$)"));
    static const QRegularExpression boldRe(QStringLiteral(R"(\*\*([^\*\n]+)\*\*)"));
    static const QRegularExpression codeRe(QStringLiteral(R"(`([^`\n]+)`)"));
    static const QRegularExpression italicRe(QStringLiteral(R"((?<!\*)\*([^\*\n]+)\*(?!\*))"));

    const QStringList rawLines = escaped.split(QLatin1Char('\n'));
    QStringList outLines;
    outLines.reserve(rawLines.size());
    bool prevBlank = false;
    for (QString line : rawLines) {
        const QString stripped = line.trimmed();
        if (stripped.isEmpty()) {
            if (!prevBlank && !outLines.isEmpty())
                outLines.append(QString());
            prevBlank = true;
            continue;
        }
        prevBlank = false;

        bool isHeading = false;
        if (const auto hm = headingRe.match(stripped); hm.hasMatch()) {
            line = QStringLiteral("<b>") + hm.captured(1) + QStringLiteral("</b>");
            isHeading = true;
        } else if (const auto bm = bulletRe.match(line); bm.hasMatch()) {
            line = QStringLiteral("• ") + bm.captured(1);
        } else if (const auto om = orderedRe.match(line); om.hasMatch()) {
            line = QStringLiteral("<b>") + om.captured(1) + QStringLiteral(".</b> ") + om.captured(2);
        }

        if (!isHeading)
            line.replace(boldRe, QStringLiteral("<b>\\1</b>"));
        line.replace(codeRe, QStringLiteral("<code>\\1</code>"));
        line.replace(italicRe, QStringLiteral("<i>\\1</i>"));
        outLines.append(line);
    }

    while (!outLines.isEmpty() && outLines.last().isEmpty())
        outLines.removeLast();
    return outLines.join(QStringLiteral("<br>"));
}

QString BezzController::formatTotalDuration(const QList<MediaItem> &items) {
    if (items.isEmpty())
        return {};
    int totalSec = 0;
    int liveCount = 0;
    for (const MediaItem &m : items) {
        if (m.live)
            ++liveCount;
        else if (m.durationSec > 0)
            totalSec += m.durationSec;
    }
    if (totalSec <= 0)
        return liveCount > 0 ? QStringLiteral("LIVE") : QString();
    const int hours = totalSec / 3600;
    const int mins = (totalSec % 3600) / 60;
    if (hours > 0)
        return QStringLiteral("%1h %2m").arg(hours).arg(mins);
    return QStringLiteral("%1m").arg(qMax(1, mins));
}

QVariantMap BezzController::buildSmartChannelCard(const SmartChannel &sc, const QString &sourceNote) const {
    QVariantList cardItems;
    cardItems.reserve(sc.items.size());
    for (const MediaItem &m : sc.items)
        cardItems.append(m.toVariantMap());
    return QVariantMap{
        {QStringLiteral("kind"), QStringLiteral("smart_channel")},
        {QStringLiteral("title"), sc.title.isEmpty() ? deriveSmartChannelTitle(sc.query) : sc.title},
        {QStringLiteral("query"), sc.query},
        {QStringLiteral("sourceNote"), sourceNote},
        {QStringLiteral("savedChannelId"), sc.id},
        {QStringLiteral("itemCount"), static_cast<int>(sc.items.size())},
        {QStringLiteral("totalDurationLabel"), formatTotalDuration(sc.items)},
        {QStringLiteral("items"), cardItems},
    };
}

QString BezzController::preferredHarness() const {
    const QString pref = m_consent.preferredHarness.trimmed().toLower();
    return pref.isEmpty() ? QStringLiteral("auto") : pref;
}

QString BezzController::effectiveHarness() const {
    if (!m_consent.isGranted() || !m_consent.scopeOsAgentAcp)
        return QStringLiteral("curator");
    const QString pref = preferredHarness();
    if (pref == QStringLiteral("curator"))
        return QStringLiteral("curator");
    if (pref != QStringLiteral("auto"))
        return pref;
    if (!m_hostInfo.defaultAgent.isEmpty())
        return m_hostInfo.defaultAgent;
    if (!m_hostInfo.installedAgents.isEmpty())
        return m_hostInfo.installedAgents.first();
    return QStringLiteral("curator");
}

bool BezzController::osAgentActive() const {
    const QString eff = effectiveHarness();
    if (eff == QStringLiteral("curator"))
        return false;
    const QString transport = OmarchyHostProbe::harnessTransport(eff);
    if (transport == QStringLiteral("acp"))
        return m_acp.isConnected();
    return transport == QStringLiteral("cli");
}

QString BezzController::effectiveHarnessBadge() const {
    const QString eff = effectiveHarness();
    if (eff == QStringLiteral("curator"))
        return tr("Local");
    const QString transport = OmarchyHostProbe::harnessTransport(eff);
    if (transport == QStringLiteral("acp") && !m_acp.isConnected())
        return eff + QStringLiteral(" …");
    const QString model = activeModelId();
    if (!model.isEmpty()) {
        QString shortModel = model.section(QLatin1Char('/'), -1);
        if (shortModel.size() > 16)
            shortModel = shortModel.left(16);
        return eff + QStringLiteral(" · ") + shortModel;
    }
    return eff;
}

QVariantList BezzController::availableHarnesses() const {
    QVariantList out;
    const QString osDef = m_hostInfo.defaultAgent.isEmpty() ? QStringLiteral("none") : m_hostInfo.defaultAgent;
    out.append(QVariantMap{
        {QStringLiteral("id"), QStringLiteral("auto")},
        {QStringLiteral("label"), tr("OS Default (%1)").arg(osDef)},
        {QStringLiteral("transport"), OmarchyHostProbe::harnessTransport(m_hostInfo.defaultAgent)},
    });
    for (const HarnessDescriptor &h : m_hostInfo.harnesses) {
        out.append(QVariantMap{
            {QStringLiteral("id"), h.id},
            {QStringLiteral("label"), h.label},
            {QStringLiteral("transport"), h.transport},
        });
    }
    out.append(QVariantMap{
        {QStringLiteral("id"), QStringLiteral("curator")},
        {QStringLiteral("label"), tr("Local Curator (No LLM)")},
        {QStringLiteral("transport"), QStringLiteral("curator")},
    });
    return out;
}

QVariantList BezzController::availableModels() const {
    if (m_acp.isConnected() && !m_acp.availableModels().isEmpty())
        return m_acp.availableModels();
    QVariantList local;
    for (const QString &m : m_hostInfo.localModels) {
        local.append(QVariantMap{
            {QStringLiteral("modelId"), m},
            {QStringLiteral("name"), m},
        });
    }
    return local;
}

QString BezzController::activeModelId() const {
    if (m_acp.isConnected() && !m_acp.modelId().isEmpty())
        return m_acp.modelId();
    return m_consent.preferredModel;
}

bool BezzController::youtubeEnabled() const {
    return m_backend && m_backend->connectors()->youtubeEnabled();
}

bool BezzController::peertubeEnabled() const {
    return m_backend && m_backend->connectors()->peertubeEnabled();
}

bool BezzController::archiveEnabled() const {
    return m_backend && m_backend->connectors()->archiveEnabled();
}

bool BezzController::nasaEnabled() const {
    return m_backend && m_backend->connectors()->nasaEnabled();
}

bool BezzController::cccEnabled() const {
    return m_backend && m_backend->connectors()->cccEnabled();
}

bool BezzController::iptvOrgEnabled() const {
    return m_backend && m_backend->connectors()->iptvOrgEnabled();
}

bool BezzController::localMediaEnabled() const {
    return m_backend && m_backend->connectors()->localMediaEnabled();
}

void BezzController::setYoutubeEnabled(bool on) {
    if (!m_backend || m_backend->connectors()->youtubeEnabled() == on)
        return;
    m_backend->connectors()->setYoutubeEnabled(on);
    m_backend->persistSettings();
    emit connectorsChanged();
}

void BezzController::setPeertubeEnabled(bool on) {
    if (!m_backend || m_backend->connectors()->peertubeEnabled() == on)
        return;
    m_backend->connectors()->setPeertubeEnabled(on);
    m_backend->persistSettings();
    emit connectorsChanged();
}

void BezzController::setArchiveEnabled(bool on) {
    if (!m_backend || m_backend->connectors()->archiveEnabled() == on)
        return;
    m_backend->connectors()->setArchiveEnabled(on);
    m_backend->persistSettings();
    emit connectorsChanged();
}

void BezzController::setNasaEnabled(bool on) {
    if (!m_backend || m_backend->connectors()->nasaEnabled() == on)
        return;
    m_backend->connectors()->setNasaEnabled(on);
    m_backend->persistSettings();
    emit connectorsChanged();
}

void BezzController::setCccEnabled(bool on) {
    if (!m_backend || m_backend->connectors()->cccEnabled() == on)
        return;
    m_backend->connectors()->setCccEnabled(on);
    m_backend->persistSettings();
    emit connectorsChanged();
}

void BezzController::setIptvOrgEnabled(bool on) {
    if (!m_backend || m_backend->connectors()->iptvOrgEnabled() == on)
        return;
    m_backend->connectors()->setIptvOrgEnabled(on);
    m_backend->persistSettings();
    emit connectorsChanged();
}

void BezzController::setLocalMediaEnabled(bool on) {
    if (!m_backend || m_backend->connectors()->localMediaEnabled() == on)
        return;
    m_backend->connectors()->setLocalMediaEnabled(on);
    m_backend->persistSettings();
    emit connectorsChanged();
}

void BezzController::setDrivingMode(const QString &mode) {
    const QString m = mode.trimmed().toLower();
    if (m != QStringLiteral("observe") && m != QStringLiteral("codrive") && m != QStringLiteral("autopilot"))
        return;
    if (m_drivingMode == m)
        return;
    m_drivingMode = m;
    emit modeChanged();
}

void BezzController::refreshHost() {
    refreshConsent();
    ++m_hostGen;
    m_hostInfo = OmarchyHostProbe::probe(m_identity, m_mockHost);
    if (!m_mockHost && !m_osAgentWatcher.defaultAgent().isEmpty())
        m_hostInfo.defaultAgent = m_osAgentWatcher.defaultAgent();
    emit hostChanged();
    emit agentSelectionChanged();
}

void BezzController::ensureAgentReady() {
    if (!refreshConsent() || !m_consent.isGranted() || !m_consent.scopeOsAgentAcp)
        return;
    m_agentRequested = true;
    if (!m_acp.isConnected())
        connectSelectedTransport();
}

void BezzController::setPreferredHarness(const QString &harnessId) {
    if (!refreshConsent() || !m_consent.isGranted())
        return;
    const QString cleaned = harnessId.trimmed().toLower();
    const QString target = cleaned.isEmpty() ? QStringLiteral("auto") : cleaned;
    m_consent.preferredHarness = target;
    if (!acceptSavedGrant(m_consentStore.write(m_consent)))
        return;
    if (m_agentRequested && m_consent.scopeOsAgentAcp)
        connectSelectedTransport();
    emit consentChanged();
    emit agentSelectionChanged();
    emit statusChanged();
}

void BezzController::setPreferredModel(const QString &modelId) {
    if (!refreshConsent() || !m_consent.isGranted())
        return;
    const QString cleaned = modelId.trimmed();
    m_consent.preferredModel = cleaned;
    if (!acceptSavedGrant(m_consentStore.write(m_consent)))
        return;
    if (m_acp.isConnected() && !cleaned.isEmpty())
        m_acp.setModel(cleaned);
    emit consentChanged();
    emit statusChanged();
    emit agentSelectionChanged();
}

void BezzController::connectSelectedTransport() {
    if (!refreshConsent() || !m_agentRequested || !m_consent.isGranted() || !m_consent.scopeOsAgentAcp)
        return;
    const QString eff = effectiveHarness();
    const QString transport = OmarchyHostProbe::harnessTransport(eff);
    if (transport == QStringLiteral("acp")) {
        m_acp.connectAsync(eff, m_dataDir + QStringLiteral("/agent-workspace"), QCoreApplication::applicationFilePath(),
                           m_mcp.origin(), m_mcp.bearerToken(), m_consent.scopeExternalMcpRegister && m_hostInfo.mcpRegistered,
                           m_consent.preferredModel, m_mockHost);
    } else {
        m_acp.disconnectClient();
    }
}

void BezzController::grantOsAgent(const QString &defaultMode, bool scopeAcp, bool scopeMcp,
                                  bool scopeTelemetry, bool scopeSafeWrites,
                                  const QString &harnessChoice, const QString &modelChoice) {
    if (!refreshConsent() || !ConsentStore::validMode(defaultMode))
        return;
    if (!(scopeAcp || scopeMcp || scopeTelemetry || scopeSafeWrites)) {
        setLocalOnly();
        return;
    }
    const bool removeMcp = !scopeMcp && m_consent.scopeExternalMcpRegister && m_consent.mcpRegistered;
    const QString chosenHarness = harnessChoice.trimmed().isEmpty() ? preferredHarness() : harnessChoice.trimmed().toLower();
    if (!acceptSavedGrant(m_consentStore.grant(defaultMode, scopeAcp, scopeMcp, scopeTelemetry, scopeSafeWrites,
                                              chosenHarness, false, modelChoice.trimmed(), m_identity.mcpServerName)))
        return;
    ++m_hostGen; // A probe started before this choice must not change the new grant.
    if (removeMcp) {
        OmarchyHostProbe::unregisterMcpServer(m_identity, m_mockHost);
        m_hostInfo.mcpRegistered = false;
    }
    if (scopeMcp && m_hostInfo.mcpCliAvailable) {
        const auto reg = OmarchyHostProbe::registerMcpServer(QCoreApplication::applicationFilePath(), m_identity, m_mockHost);
        if (!refreshConsent())
            return;
        m_hostInfo.mcpRegistered = reg.first;
        if (reg.first && m_identity.mcpServerName != QStringLiteral("aimvc")) {
            OmarchyHostProbe::unregisterStaleMcpServer(QStringLiteral("aimvc"), m_mockHost,
                                                       /*allowCanonicalSelfMatch=*/true);
        }
        if (!refreshConsent())
            return;
        if (reg.first) {
            m_consent.mcpRegistered = true;
            if (!acceptSavedGrant(m_consentStore.write(m_consent)))
                return;
        }
    }

    m_drivingMode = m_consent.defaultMode;

    if (m_startServer) {
        if (m_daemon && m_daemon->isRunning())
            (void)m_daemon->startLoopbackHttpIfOptedIn();
    }

    m_agentRequested = scopeAcp;
    if (scopeAcp) {
        connectSelectedTransport();
    } else {
        m_acp.disconnectClient();
        m_cli.cancel();
        resetActiveTurnState();
    }

    emit consentChanged();
    emit hostChanged();
    emit modeChanged();
    emit statusChanged();
    emit agentSelectionChanged();
    emit trustStateChanged();
    if (m_backend)
        m_backend->showToast(tr("Bezz connected to %1").arg(OmarchyHostProbe::harnessDisplayName(effectiveHarness())),
                             QStringLiteral("success"));
}

// Never carry authority across revocation, file replacement or a failed save.
bool BezzController::refreshConsent() {
    if (!m_consent.isGranted())
        return true;
    const auto saved = m_consentStore.read();
    if (saved.toVariantMap() == m_consent.toVariantMap())
        return true;
    disconnectAgent(saved.isGranted() ? ConsentStore::pending() : saved);
    return false;
}

bool BezzController::acceptSavedGrant(const AgentConsentRecord &record) {
    if (record.isGranted()) {
        ++m_consentGeneration;
        m_consent = record;
        return true;
    }
    disconnectAgent(ConsentStore::pending());
    if (m_backend)
        m_backend->showToast(tr("Could not save agent permissions"), QStringLiteral("error"));
    return false;
}

void BezzController::resetActiveTurnState() {
    ++m_turnGeneration;
    m_busy = false;
    m_acpTurnActive = false;
    m_cliPrompt.clear();
    m_streamingText.clear();
    m_activeToolLabel.clear();
    m_turnPendingCard.clear();
    emit chatChanged();
}

void BezzController::disconnectAgent(const AgentConsentRecord &record) {
    ++m_hostGen;
    ++m_consentGeneration;
    m_agentRequested = false;
    m_consent = record;
    m_drivingMode = QStringLiteral("observe");
    m_acp.disconnectClient();
    m_cli.cancel();
    m_mcp.stop();
    if (m_daemon)
        m_daemon->stopLoopbackHttp();
    resetActiveTurnState();
    emit consentChanged();
    emit hostChanged();
    emit modeChanged();
    emit statusChanged();
    emit agentSelectionChanged();
    emit trustStateChanged();
}

void BezzController::setLocalOnly() {
    if (m_consent.scopeExternalMcpRegister && m_consent.mcpRegistered) {
        OmarchyHostProbe::unregisterMcpServer(m_identity, m_mockHost);
        m_hostInfo.mcpRegistered = false;
    }
    disconnectAgent(m_consentStore.setLocalOnly());
    if (m_backend)
        m_backend->showToast(m_consentStore.read().decision == m_consent.decision
                                 ? tr("Bezz set to local curator mode") : tr("Could not save agent permissions"));
}

void BezzController::revokeOsAgent() {
    if (m_hostInfo.mcpRegistered || m_consent.mcpRegistered)
        OmarchyHostProbe::unregisterMcpServer(m_identity, m_mockHost);
    m_hostInfo.mcpRegistered = false;
    disconnectAgent(m_consentStore.revoke());
    if (m_backend)
        m_backend->showToast(m_consentStore.read().decision == m_consent.decision
                                 ? tr("OS agent permissions revoked") : tr("Could not save agent permissions"));
}

void BezzController::takeWheel() {
    if (!m_wheelHeld) {
        m_wheelHeld = true;
        emit modeChanged();
        if (m_backend)
            m_backend->showToast(tr("You have the wheel — Bezz paused"));
    }
}

void BezzController::resumeAgent() {
    if (m_wheelHeld) {
        m_wheelHeld = false;
        emit modeChanged();
        if (m_backend)
            m_backend->showToast(tr("Bezz Co-Drive resumed"));
    }
}

void BezzController::clearChat() {
    m_chatEntries.clear();
    m_turnPendingCard.clear();
    appendChat(QStringLiteral("bezz"), tr("Fresh decks! Drop a mood, genre, or archive rabbit hole and I'll spin up a playlist."));
}

void BezzController::surpriseMe() {
    if (m_busy)
        return;
    static const QStringList kDeck = {
        QStringLiteral("Build a late-night synthwave and cyberpunk visual concert playlist"),
        QStringLiteral("Build a NASA 4K spacewalks and orbital Earth timelapse channel"),
        QStringLiteral("Find wild hardware hacking and Linux talks from CCC"),
        QStringLiteral("Build a retro public-domain sci-fi marathon from Internet Archive"),
        QStringLiteral("Find analog modular synthesizer live jams on PeerTube and YouTube"),
        QStringLiteral("Build a Tokyo jazz fusion and lo-fi live session archive"),
        QStringLiteral("Find free-to-air live music and culture TV channels via iptv-org"),
    };
    const QString pick = kDeck.at(m_surpriseIndex % kDeck.size());
    ++m_surpriseIndex;
    sendMessage(pick);
}

void BezzController::sendMessage(const QString &text) {
    const QString prompt = text.trimmed();
    if (prompt.isEmpty() || m_busy)
        return;

    refreshConsent();
    m_wheelHeld = false;
    emit modeChanged();
    appendChat(QStringLiteral("operator"), prompt);

    if (osAgentActive()) {
        dispatchOsAgentTurn(prompt);
    } else {
        runLocalCurator(prompt);
    }
}

void BezzController::dispatchOsAgentTurn(const QString &prompt) {
    const QString eff = effectiveHarness();
    const QString transport = OmarchyHostProbe::harnessTransport(eff);

    ++m_turnGeneration;
    m_busy = true;
    m_turnPendingCard.clear();
    m_streamingText.clear();
    m_activeToolLabel = tr("Digging through the crates with %1...").arg(OmarchyHostProbe::harnessDisplayName(eff));
    emit chatChanged();

    if (transport == QStringLiteral("acp") && m_acp.isConnected()) {
        m_acpTurnActive = true;
        m_acp.sendPrompt(buildSystemContext(), prompt);
    } else if (transport == QStringLiteral("cli")) {
        m_cliPrompt = prompt;
        m_cli.runPrompt(eff, activeModelId(), m_dataDir + QStringLiteral("/agent-workspace"),
                        QCoreApplication::applicationFilePath(), m_mcp.origin(), m_mcp.bearerToken(),
                        buildSystemContext(), prompt);
    } else {
        m_busy = false;
        m_activeToolLabel.clear();
        runLocalCurator(prompt);
    }
}

QString BezzController::buildSystemContext() const {
    QStringList lines;
    lines << QStringLiteral("You are Bezz — the charismatic, crate-digging late-night VJ and personal VoD archivist inside Omarchy Rocks.");
    lines << QStringLiteral("Voice & style: warm, playful, sharp, and concise (2-3 punchy sentences max). Use **bold** for show/track highlights or short bullets when helpful. NEVER dump raw URLs or walls of text.");
    lines << QStringLiteral("The AI Music Video Channel (musicvideochannel.ai) is the flagship 24/7 live broadcast (`mvc-live`). You help the operator explore what's on air AND curate their personal VoD archive from open sources.");
    lines << QStringLiteral("CRITICAL UI CONTRACT: Whenever you call `bezz_search_sources`, `bezz_create_smart_channel`, `bezz_update_playlist`, `bezz_reorder_playlist_tracks`, `bezz_shuffle_playlist`, `bezz_expand_playlist`, `bezz_merge_playlists`, or `bezz_import_community_playlist`, Omarchy Rocks automatically attaches a native interactive playlist card right under your reply with clickable tracks plus Save, Watch, Edit in Playlist Studio, and Share buttons.");
    lines << QStringLiteral("COMPLETE CRATE / PLAYLIST MANAGEMENT: You can inspect any crate's full tracklist & metadata (`bezz_get_playlist`), update title/folder/playMode/description/genre/mood/tags/curatorNote/favorite or add/remove/deduplicate tracks (`bezz_update_playlist`), reorder tracks by fromIndex/toIndex, explicit index permutation, or sort/reverse/interleave_creators (`bezz_reorder_playlist_tracks`), shuffle tracks in-place and optionally enable shuffle mode (`bezz_shuffle_playlist`), reorder crates in the sidebar guide (`bezz_reorder_channels`), jump straight to any track index (`bezz_play_playlist_track`), and undo any crate edit (`bezz_undo_playlist_change`).");
    lines << QStringLiteral("COMMUNITY PLAYLIST HUB (omarchyrocks.com D1): You can search featured & community playlists (`bezz_search_community_playlists`), import any playlist into the user's library (`bezz_import_community_playlist`), monitor new drops (`bezz_monitor_community_feed`), and — on enrolled Omarchy machines — publish local Smart Channels with rich metadata (`bezz_publish_playlist`), rate shared playlists 1-5 stars (`bezz_rate_community_playlist`), and post community comments (`bezz_comment_community_playlist`).");
    lines << QStringLiteral("Therefore: ALWAYS call `bezz_search_sources` (and `bezz_create_smart_channel` when asked to build/save a channel or playlist) instead of inventing titles, then write a short, fun VJ intro riffing on the vibe without listing raw URLs.");
    lines << QStringLiteral("Available open-stream connectors: youtube, peertube (SepiaSearch), archive (Internet Archive), nasa, ccc (media.ccc.de), iptv_org (legal Free-to-Air live TV), and local.");
    lines << QStringLiteral("Current driving mode: ") + m_drivingMode;
    if (m_backend && telemetryAllowed()) {
        lines << QStringLiteral("Active channel: ") + (m_backend->currentTitle().isEmpty() ? QStringLiteral("None") : m_backend->currentTitle());
        if (!m_backend->liveShowTitle().isEmpty())
            lines << QStringLiteral("AIMVC 24/7 Live On Air right now: ") + m_backend->liveShowTitle();
        lines << QStringLiteral("Total channels in guide: ") + QString::number(m_backend->totalChannelCount());
    }
    return lines.join(QLatin1Char('\n'));
}

void BezzController::runLocalCurator(const QString &prompt) {
    if (!m_backend)
        return;

    const QString low = prompt.toLower();

    if (low.contains(QStringLiteral("what's live")) || low.contains(QStringLiteral("whats live"))
        || low.contains(QStringLiteral("live right now")) || low.contains(QStringLiteral("music video channel"))
        || low.contains(QStringLiteral("aimvc")) || low.contains(QStringLiteral("omarchy rocks"))) {
        QVariantList liveItems;
        for (const QVariant &v : m_backend->channels()) {
            const QVariantMap ch = v.toMap();
            if (ch.value(QStringLiteral("live")).toBool() || ch.value(QStringLiteral("kind")).toString() == QStringLiteral("smart")) {
                liveItems.append(QVariantMap{
                    {QStringLiteral("id"), ch.value(QStringLiteral("id"))},
                    {QStringLiteral("connector"), ch.value(QStringLiteral("badge")).toString().toLower()},
                    {QStringLiteral("title"), ch.value(QStringLiteral("title"))},
                    {QStringLiteral("creator"), ch.value(QStringLiteral("subtitle"))},
                    {QStringLiteral("durationLabel"), ch.value(QStringLiteral("live")).toBool() ? QStringLiteral("LIVE") : QStringLiteral("SMART")},
                    {QStringLiteral("channelId"), ch.value(QStringLiteral("id"))},
                    {QStringLiteral("live"), ch.value(QStringLiteral("live")).toBool()},
                });
            }
        }
        const QString show = m_backend->liveShowTitle();
        const QString blurb = show.isEmpty()
            ? tr("Spinning hot on your **Omarchy Rocks & Personal Archive** lineup right now:")
            : tr("On air right now on **AI Music Video Channel**: **%1** — plus your live & archive channels below:").arg(show);
        appendChat(QStringLiteral("bezz"),
                   blurb,
                   QVariantMap{
                       {QStringLiteral("kind"), QStringLiteral("channel_picks")},
                       {QStringLiteral("title"), tr("On Air & Saved Archive")},
                       {QStringLiteral("items"), liveItems},
                   });
        return;
    }

    QString query = extractSearchQuery(prompt);
    if (low.contains(QStringLiteral("surprise me")))
        query = QStringLiteral("synthwave visual concert documentary 4k");

    const QStringList requestedConnectors = detectRequestedConnectors(prompt);
    const bool wantsBuildChannel = low.contains(QStringLiteral("channel"))
                                   || low.contains(QStringLiteral("playlist"))
                                   || low.contains(QStringLiteral("build"))
                                   || low.contains(QStringLiteral("marathon"))
                                   || low.contains(QStringLiteral("surprise"));

    m_busy = true;
    m_activeToolLabel = tr("Searching connectors for \"%1\"...").arg(query);
    emit chatChanged();

    QPointer<BezzController> self(this);
    m_backend->connectors()->searchAsync(
        query, requestedConnectors, 5,
        [self, prompt, query, wantsBuildChannel, requestedConnectors, generation = m_consentGeneration](const QList<MediaItem> &items, const QString &note) {
            if (!self || !self->m_backend)
                return;
            self->m_busy = false;
            self->m_activeToolLabel.clear();

            if (items.isEmpty()) {
                self->appendChat(QStringLiteral("bezz"),
                                 tr("I couldn't find playable results for \"%1\" right now. Try a broader topic or check your connector toggles in Settings.").arg(query));
                emit self->chatChanged();
                return;
            }

            const QStringList recent = self->telemetryAllowed() ? self->m_backend->watchHistory().mid(0, 20) : QStringList{};
            QList<MediaItem> curated;
            for (const MediaItem &item : items) {
                if (!recent.contains(item.id) || items.size() <= 4)
                    curated.append(item);
            }

            SmartChannel draft;
            draft.title = deriveSmartChannelTitle(prompt);
            draft.query = query;
            draft.connectors = requestedConnectors;
            draft.items = curated;

            if (wantsBuildChannel && self->m_drivingMode == QStringLiteral("autopilot")
                && generation == self->m_consentGeneration && self->allowSafeWrite() && !self->isPrivacyShieldBlockingEgress()) {
                const QString id = self->m_backend->saveSmartChannel(draft);
                draft.id = id;
                self->m_agentActedRecently = true;
                self->m_backend->tuneChannelById(id, true);
                self->appendChat(QStringLiteral("bezz"),
                                 tr("Dropped **%1** straight onto your TV (%2 picks from %3). Hit **Edit** anytime to remix the order in Playlist Studio.")
                                     .arg(draft.title)
                                     .arg(curated.size())
                                     .arg(note.isEmpty() ? QStringLiteral("open sources") : note),
                                 self->buildSmartChannelCard(draft, note));
            } else {
                self->appendChat(QStringLiteral("bezz"),
                                 tr("Pulled **%1** playable gems for **%2** (%3). Tap any track to preview, or save & remix it in Playlist Studio:")
                                     .arg(curated.size())
                                     .arg(query)
                                     .arg(note.isEmpty() ? QStringLiteral("open sources") : note),
                                 self->buildSmartChannelCard(draft, note));
            }
            emit self->chatChanged();
        });
}

void BezzController::playCardItem(const QVariantMap &itemMap) {
    if (!m_backend)
        return;
    const QString chId = itemMap.value(QStringLiteral("channelId")).toString();
    if (!chId.isEmpty()) {
        m_backend->tuneChannelById(chId, false);
        return;
    }
    MediaItem m;
    m.id = itemMap.value(QStringLiteral("id")).toString();
    m.connector = itemMap.value(QStringLiteral("connector"), QStringLiteral("youtube")).toString();
    m.title = itemMap.value(QStringLiteral("title")).toString();
    m.creator = itemMap.value(QStringLiteral("creator")).toString();
    m.durationSec = itemMap.value(QStringLiteral("durationSec")).toInt();
    m.thumbnailUrl = itemMap.value(QStringLiteral("thumbnailUrl")).toString();
    m.sourceUri = itemMap.value(QStringLiteral("sourceUri")).toString();
    m.playableUrl = itemMap.value(QStringLiteral("playableUrl")).toString();
    m.live = itemMap.value(QStringLiteral("live")).toBool();
    m_backend->playAdHocMediaItem(m);
}

QString BezzController::saveSmartChannelFromCard(int chatSeq, const QString &title, const QString &query,
                                                 const QVariantList &items, bool tuneImmediately) {
    if (!m_backend || items.isEmpty())
        return {};
    SmartChannel sc;
    sc.title = title.trimmed().isEmpty() ? deriveSmartChannelTitle(query) : title.trimmed();
    sc.query = query.trimmed();
    QSet<QString> conns;
    for (const QVariant &v : items) {
        const QVariantMap map = v.toMap();
        MediaItem m;
        m.id = map.value(QStringLiteral("id")).toString();
        m.connector = map.value(QStringLiteral("connector"), QStringLiteral("youtube")).toString();
        m.title = map.value(QStringLiteral("title")).toString();
        m.creator = map.value(QStringLiteral("creator")).toString();
        m.durationSec = map.value(QStringLiteral("durationSec")).toInt();
        m.thumbnailUrl = map.value(QStringLiteral("thumbnailUrl")).toString();
        m.sourceUri = map.value(QStringLiteral("sourceUri")).toString();
        m.playableUrl = map.value(QStringLiteral("playableUrl")).toString();
        m.live = map.value(QStringLiteral("live")).toBool();
        sc.items.append(m);
        conns.insert(m.connector);
    }
    sc.connectors = conns.values();
    const QString id = m_backend->saveSmartChannel(sc);

    for (int i = 0; i < m_chatEntries.size(); ++i) {
        QVariantMap entry = m_chatEntries.at(i).toMap();
        if (entry.value(QStringLiteral("seq")).toInt() == chatSeq) {
            QVariantMap card = entry.value(QStringLiteral("card")).toMap();
            card.insert(QStringLiteral("savedChannelId"), id);
            card.insert(QStringLiteral("totalDurationLabel"), formatTotalDuration(sc.items));
            card.insert(QStringLiteral("itemCount"), static_cast<int>(sc.items.size()));
            entry.insert(QStringLiteral("card"), card);
            m_chatEntries[i] = entry;
            emit chatChanged();
            break;
        }
    }

    if (tuneImmediately)
        m_backend->tuneChannelById(id, false);
    return id;
}

void BezzController::tuneChannelId(const QString &channelId) {
    if (m_backend)
        m_backend->tuneChannelById(channelId, false);
}

void BezzController::removeSmartChannel(const QString &channelId) {
    if (m_backend)
        m_backend->removeSmartChannel(channelId);
}

bool BezzController::telemetryAllowed() const {
    return m_consent.isGranted() && m_consent.scopeLiveTelemetrySpotlight
           && m_consentStore.read().toVariantMap() == m_consent.toVariantMap() && !isPrivacyShieldBlockingEgress();
}

bool BezzController::allowSafeWrite() const {
    if (m_wheelHeld)
        return false;
    if (m_consent.decision == QStringLiteral("revoked") || m_consent.decision == QStringLiteral("local_only"))
        return false;
    if (m_consent.isGranted() && (!m_consent.scopeSafeLocalWrites
                                  || m_consentStore.read().toVariantMap() != m_consent.toVariantMap()))
        return false;
    if (!m_mockHost && !m_consent.isGranted())
        return false;
    return m_drivingMode == QStringLiteral("codrive") || m_drivingMode == QStringLiteral("autopilot");
}

QJsonArray BezzController::mcpToolSpecs() {
    auto spec = [](const QString &name, const QString &desc, const QJsonObject &props, const QJsonArray &req = {}) {
        return QJsonObject{
            {QStringLiteral("name"), name},
            {QStringLiteral("description"), desc},
            {QStringLiteral("inputSchema"),
             QJsonObject{
                 {QStringLiteral("type"), QStringLiteral("object")},
                 {QStringLiteral("properties"), props},
                 {QStringLiteral("required"), req},
             }},
        };
    };

    const QJsonObject mediaItemSchema{
        {QStringLiteral("type"), QStringLiteral("object")},
        {QStringLiteral("description"), QStringLiteral("Playable media item returned by bezz_search_sources.")},
        {QStringLiteral("properties"),
         QJsonObject{
             {QStringLiteral("id"), QJsonObject{{QStringLiteral("type"), QStringLiteral("string")}, {QStringLiteral("description"), QStringLiteral("Unique item identifier")}}},
             {QStringLiteral("connector"), QJsonObject{{QStringLiteral("type"), QStringLiteral("string")}, {QStringLiteral("description"), QStringLiteral("Source connector id (youtube, peertube, archive, nasa, ccc, iptv_org, local)")}}},
             {QStringLiteral("title"), QJsonObject{{QStringLiteral("type"), QStringLiteral("string")}, {QStringLiteral("description"), QStringLiteral("Video or stream title")}}},
             {QStringLiteral("creator"), QJsonObject{{QStringLiteral("type"), QStringLiteral("string")}, {QStringLiteral("description"), QStringLiteral("Creator, channel, or archive uploader")}}},
             {QStringLiteral("durationSec"), QJsonObject{{QStringLiteral("type"), QStringLiteral("integer")}, {QStringLiteral("description"), QStringLiteral("Duration in seconds (0 for live)")}}},
             {QStringLiteral("thumbnailUrl"), QJsonObject{{QStringLiteral("type"), QStringLiteral("string")}, {QStringLiteral("description"), QStringLiteral("Poster or thumbnail HTTPS URL")}}},
             {QStringLiteral("sourceUri"), QJsonObject{{QStringLiteral("type"), QStringLiteral("string")}, {QStringLiteral("description"), QStringLiteral("Canonical source watch URL or file URI")}}},
             {QStringLiteral("playableUrl"), QJsonObject{{QStringLiteral("type"), QStringLiteral("string")}, {QStringLiteral("description"), QStringLiteral("Direct stream URL if already resolved")}}},
             {QStringLiteral("live"), QJsonObject{{QStringLiteral("type"), QStringLiteral("boolean")}, {QStringLiteral("description"), QStringLiteral("Whether the item is a live broadcast")}}},
         }},
        {QStringLiteral("required"), QJsonArray{QStringLiteral("title"), QStringLiteral("sourceUri")}},
    };

    return QJsonArray{
        spec(QStringLiteral("bezz_get_state"),
             QStringLiteral("Get active Omarchy Rocks channel, playback status, connectors, driving mode, and watch history."),
             {}),
        spec(QStringLiteral("bezz_list_channels"),
             QStringLiteral("List all channels in the local Omarchy Rocks guide (live, smart, open cinema, M3U)."),
             {}),
        spec(QStringLiteral("bezz_search_sources"),
             QStringLiteral("Search enabled open connectors (youtube, peertube, archive, nasa, ccc, iptv_org, local) for playable media."),
             {{QStringLiteral("query"), QJsonObject{{QStringLiteral("type"), QStringLiteral("string")}, {QStringLiteral("description"), QStringLiteral("Search query or topic")}}},
              {QStringLiteral("connectors"), QJsonObject{{QStringLiteral("type"), QStringLiteral("array")},
                                                         {QStringLiteral("description"), QStringLiteral("Optional list of connector ids to search")},
                                                         {QStringLiteral("items"), QJsonObject{{QStringLiteral("type"), QStringLiteral("string")}}}}},
              {QStringLiteral("limit"), QJsonObject{{QStringLiteral("type"), QStringLiteral("integer")}, {QStringLiteral("description"), QStringLiteral("Maximum items per connector (1-10)")}}}},
             {QStringLiteral("query")}),
        spec(QStringLiteral("bezz_expand_playlist"),
             QStringLiteral("Recursively discover related tracks from an existing Smart Channel's creators/collections and append deduplicated items."),
             {{QStringLiteral("channelId"), QJsonObject{{QStringLiteral("type"), QStringLiteral("string")}, {QStringLiteral("description"), QStringLiteral("Target Smart Channel ID")}}},
              {QStringLiteral("targetNewItems"), QJsonObject{{QStringLiteral("type"), QStringLiteral("integer")}, {QStringLiteral("description"), QStringLiteral("Target count of new items to append (1-15)")}}}},
             {QStringLiteral("channelId")}),
        spec(QStringLiteral("bezz_merge_playlists"),
             QStringLiteral("Merge all deduplicated items from sourceChannelId into targetChannelId."),
             {{QStringLiteral("sourceChannelId"), QJsonObject{{QStringLiteral("type"), QStringLiteral("string")}, {QStringLiteral("description"), QStringLiteral("Source Smart Channel ID")}}},
              {QStringLiteral("targetChannelId"), QJsonObject{{QStringLiteral("type"), QStringLiteral("string")}, {QStringLiteral("description"), QStringLiteral("Destination Smart Channel ID")}}},
              {QStringLiteral("removeSource"), QJsonObject{{QStringLiteral("type"), QStringLiteral("boolean")}, {QStringLiteral("description"), QStringLiteral("Delete source channel after merging")}}}},
             {QStringLiteral("sourceChannelId"), QStringLiteral("targetChannelId")}),
        spec(QStringLiteral("bezz_tune_channel"),
             QStringLiteral("Tune the local Omarchy Rocks player to a channel ID (e.g. mvc-live or smart-*)."),
             {{QStringLiteral("channelId"), QJsonObject{{QStringLiteral("type"), QStringLiteral("string")}, {QStringLiteral("description"), QStringLiteral("Channel ID to tune")}}}},
             {QStringLiteral("channelId")}),
        spec(QStringLiteral("bezz_create_smart_channel"),
             QStringLiteral("Create or update a persistent local Smart Channel from curated MediaItems with optional metadata (description, genre, mood, tags, curatorNote)."),
             {{QStringLiteral("title"), QJsonObject{{QStringLiteral("type"), QStringLiteral("string")}, {QStringLiteral("description"), QStringLiteral("Playlist display title")}}},
              {QStringLiteral("query"), QJsonObject{{QStringLiteral("type"), QStringLiteral("string")}, {QStringLiteral("description"), QStringLiteral("Originating search query or vibe")}}},
              {QStringLiteral("description"), QJsonObject{{QStringLiteral("type"), QStringLiteral("string")}, {QStringLiteral("description"), QStringLiteral("Short description of the playlist")}}},
              {QStringLiteral("genre"), QJsonObject{{QStringLiteral("type"), QStringLiteral("string")}, {QStringLiteral("description"), QStringLiteral("Primary genre (e.g. e/acc & Future, Industrial & Goth)")}}},
              {QStringLiteral("mood"), QJsonObject{{QStringLiteral("type"), QStringLiteral("string")}, {QStringLiteral("description"), QStringLiteral("Mood or atmosphere (e.g. Visionary, Nocturnal, Electric)")}}},
              {QStringLiteral("curatorNote"), QJsonObject{{QStringLiteral("type"), QStringLiteral("string")}, {QStringLiteral("description"), QStringLiteral("Optional curator note or listening tip")}}},
              {QStringLiteral("tags"), QJsonObject{{QStringLiteral("type"), QStringLiteral("array")},
                                                    {QStringLiteral("description"), QStringLiteral("Optional tags (e.g. ['omarchy', 'e/acc'])")},
                                                    {QStringLiteral("items"), QJsonObject{{QStringLiteral("type"), QStringLiteral("string")}}}}},
              {QStringLiteral("items"), QJsonObject{{QStringLiteral("type"), QStringLiteral("array")},
                                                    {QStringLiteral("description"), QStringLiteral("Curated playable media items")},
                                                    {QStringLiteral("items"), mediaItemSchema}}},
              {QStringLiteral("tune"), QJsonObject{{QStringLiteral("type"), QStringLiteral("boolean")}, {QStringLiteral("description"), QStringLiteral("Start playing the new channel immediately")}}}},
             {QStringLiteral("title"), QStringLiteral("items")}),
        spec(QStringLiteral("bezz_playback_control"),
             QStringLiteral("Control local playback: play, pause, play_pause, next_channel, prev_channel, skip_track, prev_track, reload, stop, home, mute, unmute."),
             {{QStringLiteral("action"), QJsonObject{{QStringLiteral("type"), QStringLiteral("string")}, {QStringLiteral("description"), QStringLiteral("Playback control action")}}}},
             {QStringLiteral("action")}),
        spec(QStringLiteral("bezz_remove_channel"),
             QStringLiteral("Remove a saved Smart Channel by ID (requires operator-preauthorized autopilot mode)."),
             {{QStringLiteral("channelId"), QJsonObject{{QStringLiteral("type"), QStringLiteral("string")}, {QStringLiteral("description"), QStringLiteral("Saved Smart Channel ID to delete")}}}},
             {QStringLiteral("channelId")}),
        spec(QStringLiteral("bezz_list_cast_targets"),
             QStringLiteral("Discover and list LAN screens & cast receivers (Chromecast, DLNA/UPnP TVs, AirPlay, Kodi, HDMI) plus active cast / QR relay status."),
             {{QStringLiteral("refresh"), QJsonObject{{QStringLiteral("type"), QStringLiteral("boolean")}, {QStringLiteral("description"), QStringLiteral("Trigger a fresh LAN discovery scan")}}}}),
        spec(QStringLiteral("bezz_cast_to_device"),
             QStringLiteral("Cast the active stream to a LAN deviceId (or pass 'lan_web' to start the opt-in LAN Web Receiver + QR link)."),
             {{QStringLiteral("deviceId"), QJsonObject{{QStringLiteral("type"), QStringLiteral("string")}, {QStringLiteral("description"), QStringLiteral("Target cast device ID or 'lan_web'")}}}},
             {QStringLiteral("deviceId")}),
        spec(QStringLiteral("bezz_stop_cast"),
             QStringLiteral("Stop active casting and tear down the opt-in LAN Web Receiver relay."),
             {}),
        spec(QStringLiteral("bezz_set_skin"),
             QStringLiteral("Switch the active Omarchy Rocks visual skin (e.g. 'aimvc-lunar', 'solunaria', or any installed custom skin ID)."),
             {{QStringLiteral("skinId"), QJsonObject{{QStringLiteral("type"), QStringLiteral("string")}, {QStringLiteral("description"), QStringLiteral("Skin identifier to activate (e.g. aimvc-lunar or solunaria)")}}}},
             {QStringLiteral("skinId")}),
        spec(QStringLiteral("bezz_search_community_playlists"),
             QStringLiteral("Full-text search featured & community-shared playlists on the omarchyrocks.com D1 hub by keyword, genre, mood, artist, track, or tag."),
             {{QStringLiteral("query"), QJsonObject{{QStringLiteral("type"), QStringLiteral("string")}, {QStringLiteral("description"), QStringLiteral("Optional search keywords (title, track, artist, genre, mood)")}}},
              {QStringLiteral("tag"), QJsonObject{{QStringLiteral("type"), QStringLiteral("string")}, {QStringLiteral("description"), QStringLiteral("Optional single tag filter (e.g. omarchy, e/acc, goth)")}}},
              {QStringLiteral("genre"), QJsonObject{{QStringLiteral("type"), QStringLiteral("string")}, {QStringLiteral("description"), QStringLiteral("Optional genre filter")}}},
              {QStringLiteral("mood"), QJsonObject{{QStringLiteral("type"), QStringLiteral("string")}, {QStringLiteral("description"), QStringLiteral("Optional mood filter")}}},
              {QStringLiteral("featuredOnly"), QJsonObject{{QStringLiteral("type"), QStringLiteral("boolean")}, {QStringLiteral("description"), QStringLiteral("Return only curated featured playlists")}}},
              {QStringLiteral("sort"), QJsonObject{{QStringLiteral("type"), QStringLiteral("string")}, {QStringLiteral("description"), QStringLiteral("Sort order: featured, recent, rating, popular, or imports")}}},
              {QStringLiteral("limit"), QJsonObject{{QStringLiteral("type"), QStringLiteral("integer")}, {QStringLiteral("description"), QStringLiteral("Max playlists to return (1-25, default 10)")}}}}),
        spec(QStringLiteral("bezz_import_community_playlist"),
             QStringLiteral("Import a community playlist from the omarchyrocks.com D1 hub by ID or slug into the local Omarchy Rocks guide."),
             {{QStringLiteral("playlistId"), QJsonObject{{QStringLiteral("type"), QStringLiteral("string")}, {QStringLiteral("description"), QStringLiteral("Community playlist ID (pl_...) or slug")}}},
              {QStringLiteral("tune"), QJsonObject{{QStringLiteral("type"), QStringLiteral("boolean")}, {QStringLiteral("description"), QStringLiteral("Start playing the imported playlist immediately")}}}},
             {QStringLiteral("playlistId")}),
        spec(QStringLiteral("bezz_publish_playlist"),
             QStringLiteral("Share one of the user's local Smart Channels (with metadata) to the omarchyrocks.com D1 Community Playlist Hub. Requires an enrolled Omarchy machine."),
             {{QStringLiteral("channelId"), QJsonObject{{QStringLiteral("type"), QStringLiteral("string")}, {QStringLiteral("description"), QStringLiteral("Local Smart Channel ID to publish")}}},
              {QStringLiteral("authorHandle"), QJsonObject{{QStringLiteral("type"), QStringLiteral("string")}, {QStringLiteral("description"), QStringLiteral("Optional creator handle or nickname")}}},
              {QStringLiteral("description"), QJsonObject{{QStringLiteral("type"), QStringLiteral("string")}, {QStringLiteral("description"), QStringLiteral("Optional short description of the playlist")}}},
              {QStringLiteral("genre"), QJsonObject{{QStringLiteral("type"), QStringLiteral("string")}, {QStringLiteral("description"), QStringLiteral("Optional primary genre")}}},
              {QStringLiteral("mood"), QJsonObject{{QStringLiteral("type"), QStringLiteral("string")}, {QStringLiteral("description"), QStringLiteral("Optional mood")}}},
              {QStringLiteral("curatorNote"), QJsonObject{{QStringLiteral("type"), QStringLiteral("string")}, {QStringLiteral("description"), QStringLiteral("Optional curator note")}}},
              {QStringLiteral("tags"), QJsonObject{{QStringLiteral("type"), QStringLiteral("array")},
                                                    {QStringLiteral("description"), QStringLiteral("Optional list of tags (e.g. ['omarchy', 'e/acc'])")},
                                                    {QStringLiteral("items"), QJsonObject{{QStringLiteral("type"), QStringLiteral("string")}}}}}},
             {QStringLiteral("channelId")}),
        spec(QStringLiteral("bezz_rate_community_playlist"),
             QStringLiteral("Rate a shared community playlist 1-5 stars on the omarchyrocks.com D1 hub. Requires an enrolled Omarchy machine."),
             {{QStringLiteral("playlistId"), QJsonObject{{QStringLiteral("type"), QStringLiteral("string")}, {QStringLiteral("description"), QStringLiteral("Community playlist ID (pl_...) or slug")}}},
              {QStringLiteral("score"), QJsonObject{{QStringLiteral("type"), QStringLiteral("integer")}, {QStringLiteral("description"), QStringLiteral("Star rating from 1 to 5")}}}},
             {QStringLiteral("playlistId"), QStringLiteral("score")}),
        spec(QStringLiteral("bezz_comment_community_playlist"),
             QStringLiteral("Post a comment on a shared community playlist on the omarchyrocks.com D1 hub. Requires an enrolled Omarchy machine."),
             {{QStringLiteral("playlistId"), QJsonObject{{QStringLiteral("type"), QStringLiteral("string")}, {QStringLiteral("description"), QStringLiteral("Community playlist ID (pl_...) or slug")}}},
              {QStringLiteral("body"), QJsonObject{{QStringLiteral("type"), QStringLiteral("string")}, {QStringLiteral("description"), QStringLiteral("Comment body (2-600 characters)")}}}},
             {QStringLiteral("playlistId"), QStringLiteral("body")}),
        spec(QStringLiteral("bezz_monitor_community_feed"),
             QStringLiteral("Monitor the omarchyrocks.com D1 Community Playlist Hub for newly shared or updated playlists and tracks since the last check."),
             {{QStringLiteral("since"), QJsonObject{{QStringLiteral("type"), QStringLiteral("string")}, {QStringLiteral("description"), QStringLiteral("Optional ISO-8601 UTC timestamp; defaults to the last saved monitor cursor")}}},
              {QStringLiteral("tags"), QJsonObject{{QStringLiteral("type"), QStringLiteral("array")},
                                                    {QStringLiteral("description"), QStringLiteral("Optional list of tags to watch (e.g. ['omarchy', 'e/acc'])")},
                                                    {QStringLiteral("items"), QJsonObject{{QStringLiteral("type"), QStringLiteral("string")}}}}},
              {QStringLiteral("limit"), QJsonObject{{QStringLiteral("type"), QStringLiteral("integer")}, {QStringLiteral("description"), QStringLiteral("Max new playlists to return (1-25, default 10)")}}},
              {QStringLiteral("advanceCursor"), QJsonObject{{QStringLiteral("type"), QStringLiteral("boolean")}, {QStringLiteral("description"), QStringLiteral("Save the returned nextCursor so future checks only show newer drops (default true)")}}}}),
        spec(QStringLiteral("bezz_get_playlist"),
             QStringLiteral("Inspect a saved Smart Channel / crate in detail: metadata (title, folder, playMode, description, genre, mood, tags, curatorNote, favorite), active cursor, and full indexed tracklist."),
             {{QStringLiteral("channelId"), QJsonObject{{QStringLiteral("type"), QStringLiteral("string")}, {QStringLiteral("description"), QStringLiteral("Saved Smart Channel ID to inspect")}}}},
             {QStringLiteral("channelId")}),
        spec(QStringLiteral("bezz_update_playlist"),
             QStringLiteral("Update a saved Smart Channel / crate: change metadata (title, folder, playMode, description, genre, mood, tags, curatorNote, favorite), append new MediaItems, remove tracks by index or sourceUri, or deduplicate tracks."),
             {{QStringLiteral("channelId"), QJsonObject{{QStringLiteral("type"), QStringLiteral("string")}, {QStringLiteral("description"), QStringLiteral("Target Smart Channel ID to update")}}},
              {QStringLiteral("title"), QJsonObject{{QStringLiteral("type"), QStringLiteral("string")}, {QStringLiteral("description"), QStringLiteral("Optional new display title")}}},
              {QStringLiteral("folder"), QJsonObject{{QStringLiteral("type"), QStringLiteral("string")}, {QStringLiteral("description"), QStringLiteral("Optional folder / category name")}}},
              {QStringLiteral("playMode"), QJsonObject{{QStringLiteral("type"), QStringLiteral("string")}, {QStringLiteral("description"), QStringLiteral("Playback mode: sequential, shuffle, or loop")}}},
              {QStringLiteral("description"), QJsonObject{{QStringLiteral("type"), QStringLiteral("string")}, {QStringLiteral("description"), QStringLiteral("Optional playlist description")}}},
              {QStringLiteral("genre"), QJsonObject{{QStringLiteral("type"), QStringLiteral("string")}, {QStringLiteral("description"), QStringLiteral("Optional primary genre")}}},
              {QStringLiteral("mood"), QJsonObject{{QStringLiteral("type"), QStringLiteral("string")}, {QStringLiteral("description"), QStringLiteral("Optional mood or vibe")}}},
              {QStringLiteral("curatorNote"), QJsonObject{{QStringLiteral("type"), QStringLiteral("string")}, {QStringLiteral("description"), QStringLiteral("Optional curator note")}}},
              {QStringLiteral("tags"), QJsonObject{{QStringLiteral("type"), QStringLiteral("array")},
                                                    {QStringLiteral("description"), QStringLiteral("Optional replacement tag list")},
                                                    {QStringLiteral("items"), QJsonObject{{QStringLiteral("type"), QStringLiteral("string")}}}}},
              {QStringLiteral("favorite"), QJsonObject{{QStringLiteral("type"), QStringLiteral("boolean")}, {QStringLiteral("description"), QStringLiteral("Pin or unpin this crate as a favorite")}}},
              {QStringLiteral("addItems"), QJsonObject{{QStringLiteral("type"), QStringLiteral("array")},
                                                        {QStringLiteral("description"), QStringLiteral("Optional new MediaItems to append (deduplicated)")},
                                                        {QStringLiteral("items"), mediaItemSchema}}},
              {QStringLiteral("removeIndices"), QJsonObject{{QStringLiteral("type"), QStringLiteral("array")},
                                                             {QStringLiteral("description"), QStringLiteral("Optional 0-based track indices to remove")},
                                                             {QStringLiteral("items"), QJsonObject{{QStringLiteral("type"), QStringLiteral("integer")}}}}},
              {QStringLiteral("removeSourceUris"), QJsonObject{{QStringLiteral("type"), QStringLiteral("array")},
                                                                {QStringLiteral("description"), QStringLiteral("Optional track sourceUris or item IDs to remove")},
                                                                {QStringLiteral("items"), QJsonObject{{QStringLiteral("type"), QStringLiteral("string")}}}}},
              {QStringLiteral("deduplicate"), QJsonObject{{QStringLiteral("type"), QStringLiteral("boolean")}, {QStringLiteral("description"), QStringLiteral("Remove duplicate tracks in this crate")}}}},
             {QStringLiteral("channelId")}),
        spec(QStringLiteral("bezz_reorder_playlist_tracks"),
             QStringLiteral("Reorder tracks inside a Smart Channel / crate by moving one track (fromIndex -> toIndex), applying an explicit 0-based permutation (order), or sorting (sortBy: title, creator, duration, reverse, or interleave_creators)."),
             {{QStringLiteral("channelId"), QJsonObject{{QStringLiteral("type"), QStringLiteral("string")}, {QStringLiteral("description"), QStringLiteral("Target Smart Channel ID")}}},
              {QStringLiteral("fromIndex"), QJsonObject{{QStringLiteral("type"), QStringLiteral("integer")}, {QStringLiteral("description"), QStringLiteral("0-based source track index to move")}}},
              {QStringLiteral("toIndex"), QJsonObject{{QStringLiteral("type"), QStringLiteral("integer")}, {QStringLiteral("description"), QStringLiteral("0-based destination track index")}}},
              {QStringLiteral("order"), QJsonObject{{QStringLiteral("type"), QStringLiteral("array")},
                                                     {QStringLiteral("description"), QStringLiteral("Complete 0-based permutation of track indices (e.g. [2, 0, 1])")},
                                                     {QStringLiteral("items"), QJsonObject{{QStringLiteral("type"), QStringLiteral("integer")}}}}},
              {QStringLiteral("sortBy"), QJsonObject{{QStringLiteral("type"), QStringLiteral("string")}, {QStringLiteral("description"), QStringLiteral("Sort strategy: title, creator, duration, reverse, or interleave_creators")}}}},
             {QStringLiteral("channelId")}),
        spec(QStringLiteral("bezz_shuffle_playlist"),
             QStringLiteral("Shuffle the tracks of a Smart Channel / crate in place (undoable), optionally keeping the current track first and/or switching playMode to shuffle."),
             {{QStringLiteral("channelId"), QJsonObject{{QStringLiteral("type"), QStringLiteral("string")}, {QStringLiteral("description"), QStringLiteral("Target Smart Channel ID to shuffle")}}},
              {QStringLiteral("keepCurrentFirst"), QJsonObject{{QStringLiteral("type"), QStringLiteral("boolean")}, {QStringLiteral("description"), QStringLiteral("Keep the currently playing/selected track at index 0 (default true)")}}},
              {QStringLiteral("setPlayModeShuffle"), QJsonObject{{QStringLiteral("type"), QStringLiteral("boolean")}, {QStringLiteral("description"), QStringLiteral("Also set the crate's playMode to 'shuffle' (default false)")}}}},
             {QStringLiteral("channelId")}),
        spec(QStringLiteral("bezz_reorder_channels"),
             QStringLiteral("Reorder saved Smart Channels / crates in the Omarchy Rocks channel guide either by moving sourceId to targetId's position or by supplying orderedIds."),
             {{QStringLiteral("sourceId"), QJsonObject{{QStringLiteral("type"), QStringLiteral("string")}, {QStringLiteral("description"), QStringLiteral("Smart Channel ID to move")}}},
              {QStringLiteral("targetId"), QJsonObject{{QStringLiteral("type"), QStringLiteral("string")}, {QStringLiteral("description"), QStringLiteral("Destination Smart Channel ID position")}}},
              {QStringLiteral("orderedIds"), QJsonObject{{QStringLiteral("type"), QStringLiteral("array")},
                                                          {QStringLiteral("description"), QStringLiteral("Ordered list of Smart Channel IDs to place first in the guide")},
                                                          {QStringLiteral("items"), QJsonObject{{QStringLiteral("type"), QStringLiteral("string")}}}}}}),
        spec(QStringLiteral("bezz_play_playlist_track"),
             QStringLiteral("Jump directly to a specific 0-based track index inside a saved Smart Channel / crate and start playing it (with RAM-only VaultStreamProxy fallback for unhydrated smart-linked-* channels)."),
             {{QStringLiteral("channelId"), QJsonObject{{QStringLiteral("type"), QStringLiteral("string")}, {QStringLiteral("description"), QStringLiteral("Target Smart Channel ID")}}},
              {QStringLiteral("index"), QJsonObject{{QStringLiteral("type"), QStringLiteral("integer")}, {QStringLiteral("description"), QStringLiteral("0-based track index inside the crate")}}}},
             {QStringLiteral("channelId"), QStringLiteral("index")}),
        spec(QStringLiteral("bezz_undo_playlist_change"),
             QStringLiteral("Undo the most recent playlist or crate edit (same undo stack as Ctrl+Z)."),
             {}),
        spec(QStringLiteral("bezz_sync_local_studio_playlists"),
             QStringLiteral("Scan approved local Omarchy studio roots (~/Media/djsquircle/sets, ~/Media, ~/Videos, localMediaDir) for finished master videos and auto-create or refresh deterministic Local Studio Smart Channels without touching user playlists."),
             {{QStringLiteral("silent"), QJsonObject{{QStringLiteral("type"), QStringLiteral("boolean")},
                                                      {QStringLiteral("description"), QStringLiteral("Suppress desktop toast notification (default true)")}}}}),
        spec(QStringLiteral("bezz_search_library"),
             QStringLiteral("Search the operator's private sovereign Vault catalog and return opaque content_ref handles with minimal metadata (never raw local filesystem paths). Blocked under local_only Privacy Shield and escalated to ExceptionGate if session taint is latched."),
             {{QStringLiteral("query"), QJsonObject{{QStringLiteral("type"), QStringLiteral("string")},
                                                    {QStringLiteral("description"), QStringLiteral("Optional search query matching title, project, or tags")}}},
              {QStringLiteral("limit"), QJsonObject{{QStringLiteral("type"), QStringLiteral("integer")},
                                                    {QStringLiteral("description"), QStringLiteral("Max items to return (1..50, default 20)")}}}}),
        spec(QStringLiteral("bezz_vault_send"),
             QStringLiteral("Encrypt selected local Vault items (X-Wing + per-chunk AES-256-GCM + SHA-256 Merkle) and upload to the user's Creator Cubi Vault via the Nexartis Thread Mesh add-on. Requires ecosystem Sentinel enrollment, clear Privacy Shield, and explicit ExceptionGate approval."),
             {{QStringLiteral("paths"), QJsonObject{{QStringLiteral("type"), QStringLiteral("array")},
                                                    {QStringLiteral("description"), QStringLiteral("Optional local Vault file paths to encrypt & upload; defaults to currently selected Vault items")},
                                                    {QStringLiteral("items"), QJsonObject{{QStringLiteral("type"), QStringLiteral("string")}}}}},
              {QStringLiteral("cubiDomainId"), QJsonObject{{QStringLiteral("type"), QStringLiteral("string")},
                                                           {QStringLiteral("description"), QStringLiteral("Target Creator Cubi domain ID")}}},
              {QStringLiteral("recipientKid"), QJsonObject{{QStringLiteral("type"), QStringLiteral("string")},
                                                           {QStringLiteral("description"), QStringLiteral("Optional opaque target device/peer X-Wing kid")}}},
              {QStringLiteral("summaryLabel"), QJsonObject{{QStringLiteral("type"), QStringLiteral("string")},
                                                           {QStringLiteral("description"), QStringLiteral("Short human-readable label (<=160 chars)")}}}}),
        spec(QStringLiteral("bezz_vault_pull"),
             QStringLiteral("Pull, verify SHA-256 Merkle root, and decrypt waiting encrypted Share Vault bundles from Creator Cubi into the local Omarchy Vault. Requires clear Privacy Shield and explicit ExceptionGate approval."),
             {{QStringLiteral("cubiDomainId"), QJsonObject{{QStringLiteral("type"), QStringLiteral("string")},
                                                           {QStringLiteral("description"), QStringLiteral("Creator Cubi domain ID")}}},
              {QStringLiteral("bundleId"), QJsonObject{{QStringLiteral("type"), QStringLiteral("string")},
                                                       {QStringLiteral("description"), QStringLiteral("Optional specific bundle_id (vb_...) to pull")}}}}),
        spec(QStringLiteral("bezz_vault_list"),
             QStringLiteral("List and filter locally indexed Omarchy Vault videos (read-only) with SHA-256, project, duration, resolution, and OCME upload status so agents can curate clips before Share Vault transfers."),
             {{QStringLiteral("filterMode"), QJsonObject{{QStringLiteral("type"), QStringLiteral("string")},
                                                         {QStringLiteral("description"), QStringLiteral("Optional filter: all, not_uploaded, or uploaded")}}},
              {QStringLiteral("project"), QJsonObject{{QStringLiteral("type"), QStringLiteral("string")},
                                                      {QStringLiteral("description"), QStringLiteral("Optional exact project slug filter (e.g. ocme-open-media-kit)")}}},
              {QStringLiteral("query"), QJsonObject{{QStringLiteral("type"), QStringLiteral("string")},
                                                    {QStringLiteral("description"), QStringLiteral("Optional case-insensitive substring or SHA-256 prefix filter")}}},
              {QStringLiteral("limit"), QJsonObject{{QStringLiteral("type"), QStringLiteral("integer")},
                                                    {QStringLiteral("description"), QStringLiteral("Maximum items to return (1-100, default 25)")}}},
              {QStringLiteral("offset"), QJsonObject{{QStringLiteral("type"), QStringLiteral("integer")},
                                                     {QStringLiteral("description"), QStringLiteral("0-based pagination offset (default 0)")}}}}),
        spec(QStringLiteral("bezz_vault_transfers"),
             QStringLiteral("Read-only snapshot of active and pending Share Vault / Linked Playlist chunked transfers, aggregate bytes, and Privacy Shield pause state."),
             {{QStringLiteral("playlistId"), QJsonObject{{QStringLiteral("type"), QStringLiteral("string")},
                                                         {QStringLiteral("description"), QStringLiteral("Optional linked playlist_id (lp_...) filter")}}}}),
        spec(QStringLiteral("bezz_playlist_link_status"),
             QStringLiteral("List linked playlists, local/cloud hydration counts, and per-playlist local sync_settings (read-only)."),
             {{QStringLiteral("playlistId"), QJsonObject{{QStringLiteral("type"), QStringLiteral("string")},
                                                         {QStringLiteral("description"), QStringLiteral("Optional linked playlist_id (lp_...) to inspect")}}}}),
        spec(QStringLiteral("bezz_playlist_link_create"),
             QStringLiteral("Create an E2EE linked playlist anchored to a Creator Cubi domain and X-Wing member kids. Requires clear Privacy Shield and explicit ExceptionGate approval."),
             {{QStringLiteral("title"), QJsonObject{{QStringLiteral("type"), QStringLiteral("string")},
                                                    {QStringLiteral("description"), QStringLiteral("Linked playlist title (1-200 chars)")}}},
              {QStringLiteral("cubiDomainId"), QJsonObject{{QStringLiteral("type"), QStringLiteral("string")},
                                                           {QStringLiteral("description"), QStringLiteral("Creator Cubi domain ID")}}},
              {QStringLiteral("memberKids"), QJsonObject{{QStringLiteral("type"), QStringLiteral("array")},
                                                         {QStringLiteral("description"), QStringLiteral("Optional peer/collaborator device kids")},
                                                         {QStringLiteral("items"), QJsonObject{{QStringLiteral("type"), QStringLiteral("string")}}}}},
              {QStringLiteral("syncMode"), QJsonObject{{QStringLiteral("type"), QStringLiteral("string")},
                                                       {QStringLiteral("description"), QStringLiteral("Sync mode: single_owner, collaborative_append, or collaborative_full")}}}},
             {QStringLiteral("title"), QStringLiteral("cubiDomainId")}),
        spec(QStringLiteral("bezz_playlist_link_accept"),
             QStringLiteral("Accept an E2EE linked playlist invitation or omarchy-rocks://linked-playlist/... link (defaults to metadata_only local sync). Requires clear Privacy Shield and ExceptionGate approval."),
             {{QStringLiteral("playlistId"), QJsonObject{{QStringLiteral("type"), QStringLiteral("string")},
                                                         {QStringLiteral("description"), QStringLiteral("Linked playlist ID (lp_...)")}}},
              {QStringLiteral("manifestBundleId"), QJsonObject{{QStringLiteral("type"), QStringLiteral("string")},
                                                               {QStringLiteral("description"), QStringLiteral("Optional manifest bundle ID (vb_...)")}}},
              {QStringLiteral("cubiDomainId"), QJsonObject{{QStringLiteral("type"), QStringLiteral("string")},
                                                           {QStringLiteral("description"), QStringLiteral("Creator Cubi domain ID")}}},
              {QStringLiteral("grantUrl"), QJsonObject{{QStringLiteral("type"), QStringLiteral("string")},
                                                       {QStringLiteral("description"), QStringLiteral("Optional authenticated Cubi grant URL")}}}},
             {QStringLiteral("playlistId"), QStringLiteral("cubiDomainId")}),
        spec(QStringLiteral("bezz_playlist_link_sync"),
             QStringLiteral("Trigger a linked playlist manifest sync and Smart Channel hydration pass. Requires clear Privacy Shield and ExceptionGate approval."),
             {{QStringLiteral("playlistId"), QJsonObject{{QStringLiteral("type"), QStringLiteral("string")},
                                                         {QStringLiteral("description"), QStringLiteral("Linked playlist ID (lp_...)")}}}},
             {QStringLiteral("playlistId")}),
        spec(QStringLiteral("bezz_playlist_link_revoke"),
             QStringLiteral("Revoke a linked playlist collaborator kid and rotate to epoch + 1. Requires clear Privacy Shield and ExceptionGate approval."),
             {{QStringLiteral("playlistId"), QJsonObject{{QStringLiteral("type"), QStringLiteral("string")},
                                                         {QStringLiteral("description"), QStringLiteral("Linked playlist ID (lp_...)")}}},
              {QStringLiteral("memberKid"), QJsonObject{{QStringLiteral("type"), QStringLiteral("string")},
                                                        {QStringLiteral("description"), QStringLiteral("Collaborator device kid to revoke")}}}},
             {QStringLiteral("playlistId"), QStringLiteral("memberKid")}),
        spec(QStringLiteral("bezz_screening_mark"),
             QStringLiteral("Drop a timestamped screening marker (omarchy.screening-marker/v1) on the active Vault or playlist video for studio review."),
             {{QStringLiteral("verdict"), QJsonObject{{QStringLiteral("type"), QStringLiteral("string")},
                                                      {QStringLiteral("description"), QStringLiteral("Marker verdict: approved, needs_fix, rejected, or note")}}},
              {QStringLiteral("category"), QJsonObject{{QStringLiteral("type"), QStringLiteral("string")},
                                                       {QStringLiteral("description"), QStringLiteral("Marker category: audio, visual, cut, pacing, metadata, legal, or general")}}},
              {QStringLiteral("note"), QJsonObject{{QStringLiteral("type"), QStringLiteral("string")},
                                                   {QStringLiteral("description"), QStringLiteral("Optional short note (<=2000 chars)")}}},
              {QStringLiteral("timecodeMs"), QJsonObject{{QStringLiteral("type"), QStringLiteral("integer")},
                                                         {QStringLiteral("description"), QStringLiteral("Optional timecode in ms (defaults to live player position)")}}},
              {QStringLiteral("rangeEndMs"), QJsonObject{{QStringLiteral("type"), QStringLiteral("integer")},
                                                         {QStringLiteral("description"), QStringLiteral("Optional range end in ms (> timecodeMs)")}}},
              {QStringLiteral("assetSha256"), QJsonObject{{QStringLiteral("type"), QStringLiteral("string")},
                                                          {QStringLiteral("description"), QStringLiteral("Optional explicit 64-hex asset SHA-256")}}},
              {QStringLiteral("targetStudioApp"), QJsonObject{{QStringLiteral("type"), QStringLiteral("string")},
                                                              {QStringLiteral("description"), QStringLiteral("Optional studio target: open-creator-studio, dj-squircle-studio, or showrunner-media-studio")}}},
              {QStringLiteral("cubicleThreadId"), QJsonObject{{QStringLiteral("type"), QStringLiteral("string")},
                                                              {QStringLiteral("description"), QStringLiteral("Optional Cubicle thread ID")}}}}),
    };
}

void BezzController::invokeMcpToolAsync(const QString &toolName, const QJsonObject &args,
                                        McpLoopbackServer::ToolResponder respond) {
    if (!m_backend) {
        respond({{QStringLiteral("ok"), false}, {QStringLiteral("error"), QStringLiteral("backend_unavailable")}});
        return;
    }

    // An async tool can outlive its chat turn even when consent has not changed.
    const auto turn = m_turnGeneration;
    if (toolName == QStringLiteral("bezz_search_sources")) {
        if (isPrivacyShieldBlockingEgress()) {
            respond({{QStringLiteral("ok"), false}, {QStringLiteral("error"), QStringLiteral("privacy_shield_egress_blocked")}});
            return;
        }
        const QString query = args.value(QStringLiteral("query")).toString().trimmed();
        if (query.isEmpty()) {
            respond({{QStringLiteral("ok"), false}, {QStringLiteral("error"), QStringLiteral("missing_query")}});
            return;
        }
        QStringList conns;
        for (const QJsonValue &v : args.value(QStringLiteral("connectors")).toArray())
            conns.append(v.toString());
        const int limit = qBound(1, args.value(QStringLiteral("limit")).toInt(5), 10);

        QPointer<BezzController> self(this);
        m_backend->connectors()->searchAsync(
            query, conns, limit, [self, turn, query, conns, respond = std::move(respond)](const QList<MediaItem> &found, const QString &note) {
                if (self && self->m_turnGeneration == turn && self->m_busy && !found.isEmpty()
                    && self->m_turnPendingCard.value(QStringLiteral("savedChannelId")).toString().isEmpty()) {
                    SmartChannel draft;
                    draft.title = deriveSmartChannelTitle(query);
                    draft.query = query;
                    draft.connectors = conns;
                    draft.items = found;
                    self->m_turnPendingCard = self->buildSmartChannelCard(draft, note);
                }
                QJsonArray arr;
                for (const MediaItem &m : found)
                    arr.append(m.toJson());
                respond({{QStringLiteral("ok"), true}, {QStringLiteral("note"), note}, {QStringLiteral("items"), arr}});
            });
        return;
    }

    // Network and token callbacks can arrive after a revoke, a replacement grant, or a shield change.
    const auto mayFinishWrite = [owner = QPointer<BezzController>(this), generation = m_consentGeneration,
                                 turn, fromAcp = m_acpTurnActive](
                                    const McpLoopbackServer::ToolResponder &reply) {
        QString reason;
        if (!owner || !owner->m_backend)
            reason = QStringLiteral("controller_destroyed");
        else if (fromAcp && owner->m_turnGeneration != turn)
            reason = QStringLiteral("acp_turn_ended");
        else if (generation != owner->m_consentGeneration || !owner->allowSafeWrite())
            reason = QStringLiteral("authority_refused_observe_or_wheel_held");
        else if (owner->isPrivacyShieldBlockingEgress())
            reason = QStringLiteral("privacy_shield_egress_blocked");
        else
            return true;
        reply({{QStringLiteral("ok"), false}, {QStringLiteral("error"), reason}});
        return false;
    };

    if (toolName == QStringLiteral("bezz_expand_playlist")) {
        if (isPrivacyShieldBlockingEgress()) {
            respond({{QStringLiteral("ok"), false}, {QStringLiteral("error"), QStringLiteral("privacy_shield_egress_blocked")}});
            return;
        }
        if (!allowSafeWrite()) {
            respond({{QStringLiteral("ok"), false}, {QStringLiteral("error"), QStringLiteral("authority_refused_observe_or_wheel_held")}});
            return;
        }
        const QString chId = args.value(QStringLiteral("channelId")).toString().trimmed();
        const SmartChannel *sc = m_backend->findSmartChannel(chId);
        if (!sc) {
            respond({{QStringLiteral("ok"), false}, {QStringLiteral("error"), QStringLiteral("channel_not_found")}});
            return;
        }
        const int targetNew = qBound(1, args.value(QStringLiteral("targetNewItems")).toInt(6), 15);
        const QString fallbackQ = sc->query.isEmpty() ? sc->title : sc->query;
        QPointer<BezzController> self(this);
        m_backend->connectors()->expandFromSeedsAsync(
            sc->items, fallbackQ, targetNew,
            [self, turn, chId, mayFinishWrite, respond = std::move(respond)](const QList<MediaItem> &found, const QString &note) {
                if (!mayFinishWrite(respond))
                    return;
                const int added = self->m_backend->appendItemsToSmartChannel(chId, found);
                self->m_agentActedRecently = true;
                if (const SmartChannel *updated = self->m_backend->findSmartChannel(chId);
                    updated && self->m_turnGeneration == turn && self->m_busy)
                    self->m_turnPendingCard = self->buildSmartChannelCard(*updated, note.isEmpty() ? QStringLiteral("Expanded") : note);
                respond({{QStringLiteral("ok"), true},
                         {QStringLiteral("channelId"), chId},
                         {QStringLiteral("addedCount"), added},
                         {QStringLiteral("note"), note}});
            });
        return;
    }

    if (toolName == QStringLiteral("bezz_search_community_playlists")) {
        if (isPrivacyShieldBlockingEgress()) {
            respond({{QStringLiteral("ok"), false}, {QStringLiteral("error"), QStringLiteral("privacy_shield_egress_blocked")}});
            return;
        }
        const QString query = args.value(QStringLiteral("query")).toString().trimmed();
        const QString tag = args.value(QStringLiteral("tag")).toString().trimmed();
        const QString genre = args.value(QStringLiteral("genre")).toString().trimmed();
        const QString mood = args.value(QStringLiteral("mood")).toString().trimmed();
        const bool featuredOnly = args.value(QStringLiteral("featuredOnly")).toBool(false);
        const QString sort = args.value(QStringLiteral("sort")).toString(QStringLiteral("featured")).trimmed();
        const int limit = qBound(1, args.value(QStringLiteral("limit")).toInt(10), 25);

        m_backend->playlistHub()->searchPlaylistsAsync(
            query, tag, genre, mood, featuredOnly, sort, limit,
            [respond = std::move(respond)](bool ok, const QJsonObject &payload, const QString &err) {
                if (!ok) {
                    respond({{QStringLiteral("ok"), false}, {QStringLiteral("error"), err}});
                    return;
                }
                respond(payload);
            });
        return;
    }

    if (toolName == QStringLiteral("bezz_import_community_playlist")) {
        if (isPrivacyShieldBlockingEgress()) {
            respond({{QStringLiteral("ok"), false}, {QStringLiteral("error"), QStringLiteral("privacy_shield_egress_blocked")}});
            return;
        }
        if (!allowSafeWrite()) {
            respond({{QStringLiteral("ok"), false}, {QStringLiteral("error"), QStringLiteral("authority_refused_observe_or_wheel_held")}});
            return;
        }
        const QString plId = args.value(QStringLiteral("playlistId")).toString().trimmed();
        if (plId.isEmpty()) {
            respond({{QStringLiteral("ok"), false}, {QStringLiteral("error"), QStringLiteral("missing_playlist_id")}});
            return;
        }
        const bool tune = args.value(QStringLiteral("tune")).toBool(false);

        QPointer<BezzController> self(this);
        m_backend->playlistHub()->fetchPlaylistAsync(
            plId, /*recordImport=*/true,
            [self, turn, tune, mayFinishWrite, respond = std::move(respond)](bool ok, const SmartChannel &ch, const QJsonObject &meta, const QString &err) {
                if (!mayFinishWrite(respond))
                    return;
                if (!ok) {
                    respond({{QStringLiteral("ok"), false}, {QStringLiteral("error"), err}});
                    return;
                }
                const QString savedId = self->m_backend->saveSmartChannel(ch);
                if (tune && !mayFinishWrite(respond))
                    return;
                if (tune)
                    self->m_backend->tuneChannelById(savedId, /*fromAgent=*/true);
                self->m_agentActedRecently = true;
                if (const SmartChannel *saved = self->m_backend->findSmartChannel(savedId);
                    saved && self->m_turnGeneration == turn && self->m_busy)
                    self->m_turnPendingCard = self->buildSmartChannelCard(*saved, QStringLiteral("Imported from omarchyrocks.com"));
                respond({{QStringLiteral("ok"), true},
                         {QStringLiteral("channelId"), savedId},
                         {QStringLiteral("title"), ch.title},
                         {QStringLiteral("trackCount"), static_cast<int>(ch.items.size())},
                         {QStringLiteral("tuned"), tune},
                         {QStringLiteral("remoteId"), meta.value(QStringLiteral("id")).toString()}});
            });
        return;
    }

    if (toolName == QStringLiteral("bezz_publish_playlist")) {
        if (isPrivacyShieldBlockingEgress()) {
            respond({{QStringLiteral("ok"), false}, {QStringLiteral("error"), QStringLiteral("privacy_shield_egress_blocked")}});
            return;
        }
        if (!allowSafeWrite()) {
            respond({{QStringLiteral("ok"), false}, {QStringLiteral("error"), QStringLiteral("authority_refused_observe_or_wheel_held")}});
            return;
        }
        if (!m_backend->enrolled()) {
            respond({{QStringLiteral("ok"), false},
                     {QStringLiteral("error"), QStringLiteral("enrollment_required")},
                     {QStringLiteral("message"), QStringLiteral("Enroll this Omarchy machine in Omarchy Rocks to publish playlists to the Community Hub.")}});
            return;
        }
        const QString chId = args.value(QStringLiteral("channelId")).toString().trimmed();
        const SmartChannel *sc = m_backend->findSmartChannel(chId);
        if (!sc) {
            respond({{QStringLiteral("ok"), false}, {QStringLiteral("error"), QStringLiteral("channel_not_found")}});
            return;
        }
        SmartChannel scCopy = *sc;
        if (!args.value(QStringLiteral("genre")).toString().trimmed().isEmpty())
            scCopy.genre = args.value(QStringLiteral("genre")).toString().trimmed();
        if (!args.value(QStringLiteral("mood")).toString().trimmed().isEmpty())
            scCopy.mood = args.value(QStringLiteral("mood")).toString().trimmed();
        if (!args.value(QStringLiteral("curatorNote")).toString().trimmed().isEmpty())
            scCopy.curatorNote = args.value(QStringLiteral("curatorNote")).toString().trimmed();

        QString author = args.value(QStringLiteral("authorHandle")).toString().trimmed();
        if (author.isEmpty() && !m_backend->enrolledEmail().isEmpty())
            author = m_backend->enrolledEmail().section(QLatin1Char('@'), 0, 0);
        const QString desc = args.value(QStringLiteral("description")).toString().trimmed();
        QStringList tags;
        for (const QJsonValue &v : args.value(QStringLiteral("tags")).toArray()) {
            const QString t = v.toString().trimmed();
            if (!t.isEmpty())
                tags.append(t);
        }

        QPointer<BezzController> self(this);
        m_backend->ensureSentinelAccessToken(
            [self, scCopy, author, desc, tags, mayFinishWrite, respond = std::move(respond)](bool tokOk, const QString &token,
                                                                              const QString &tokErr) mutable {
                if (!mayFinishWrite(respond))
                    return;
                if (!tokOk || token.isEmpty()) {
                    respond({{QStringLiteral("ok"), false},
                             {QStringLiteral("error"), QStringLiteral("enrollment_required")},
                             {QStringLiteral("message"), tokErr}});
                    return;
                }
                self->m_backend->playlistHub()->publishPlaylistAsync(
                    scCopy, author, desc, tags, token,
                    [self, respond = std::move(respond)](bool ok, const QJsonObject &payload, const QString &err) {
                        if (!ok) {
                            respond({{QStringLiteral("ok"), false}, {QStringLiteral("error"), err}});
                            return;
                        }
                        if (self)
                            self->m_agentActedRecently = true;
                        respond(payload);
                    },
                    self->m_backend->enrolledDeviceId(), self->m_backend->enrolledCreatorDid());
            });
        return;
    }

    if (toolName == QStringLiteral("bezz_rate_community_playlist")) {
        if (isPrivacyShieldBlockingEgress()) {
            respond({{QStringLiteral("ok"), false}, {QStringLiteral("error"), QStringLiteral("privacy_shield_egress_blocked")}});
            return;
        }
        if (!allowSafeWrite()) {
            respond({{QStringLiteral("ok"), false}, {QStringLiteral("error"), QStringLiteral("authority_refused_observe_or_wheel_held")}});
            return;
        }
        if (!m_backend->enrolled()) {
            respond({{QStringLiteral("ok"), false},
                     {QStringLiteral("error"), QStringLiteral("enrollment_required")},
                     {QStringLiteral("message"), QStringLiteral("Enroll this Omarchy machine to rate community playlists.")}});
            return;
        }
        const QString plId = args.value(QStringLiteral("playlistId")).toString().trimmed();
        const int score = args.value(QStringLiteral("score")).toInt(0);
        if (plId.isEmpty() || score < 1 || score > 5) {
            respond({{QStringLiteral("ok"), false}, {QStringLiteral("error"), QStringLiteral("invalid_playlist_or_score")}});
            return;
        }
        QPointer<BezzController> self(this);
        m_backend->ensureSentinelAccessToken(
            [self, plId, score, mayFinishWrite, respond = std::move(respond)](bool tokOk, const QString &token,
                                                              const QString &tokErr) mutable {
                if (!mayFinishWrite(respond))
                    return;
                if (!tokOk || token.isEmpty()) {
                    respond({{QStringLiteral("ok"), false},
                             {QStringLiteral("error"), QStringLiteral("enrollment_required")},
                             {QStringLiteral("message"), tokErr}});
                    return;
                }
                self->m_backend->playlistHub()->ratePlaylistAsync(
                    plId, score, token, self->m_backend->enrolledDeviceId(), self->m_backend->enrolledCreatorDid(),
                    [self, respond = std::move(respond)](bool ok, const QJsonObject &payload, const QString &err) {
                        if (!ok) {
                            respond({{QStringLiteral("ok"), false}, {QStringLiteral("error"), err}});
                            return;
                        }
                        if (self)
                            self->m_agentActedRecently = true;
                        respond(payload);
                    });
            });
        return;
    }

    if (toolName == QStringLiteral("bezz_comment_community_playlist")) {
        if (isPrivacyShieldBlockingEgress()) {
            respond({{QStringLiteral("ok"), false}, {QStringLiteral("error"), QStringLiteral("privacy_shield_egress_blocked")}});
            return;
        }
        if (!allowSafeWrite()) {
            respond({{QStringLiteral("ok"), false}, {QStringLiteral("error"), QStringLiteral("authority_refused_observe_or_wheel_held")}});
            return;
        }
        if (!m_backend->enrolled()) {
            respond({{QStringLiteral("ok"), false},
                     {QStringLiteral("error"), QStringLiteral("enrollment_required")},
                     {QStringLiteral("message"), QStringLiteral("Enroll this Omarchy machine to comment on community playlists.")}});
            return;
        }
        const QString plId = args.value(QStringLiteral("playlistId")).toString().trimmed();
        const QString body = args.value(QStringLiteral("body")).toString().trimmed();
        if (plId.isEmpty() || body.size() < 2) {
            respond({{QStringLiteral("ok"), false}, {QStringLiteral("error"), QStringLiteral("invalid_playlist_or_comment")}});
            return;
        }
        const QString author = m_backend->enrolledEmail().section(QLatin1Char('@'), 0, 0);
        QPointer<BezzController> self(this);
        m_backend->ensureSentinelAccessToken(
            [self, plId, body, author, mayFinishWrite, respond = std::move(respond)](bool tokOk, const QString &token,
                                                                     const QString &tokErr) mutable {
                if (!mayFinishWrite(respond))
                    return;
                if (!tokOk || token.isEmpty()) {
                    respond({{QStringLiteral("ok"), false},
                             {QStringLiteral("error"), QStringLiteral("enrollment_required")},
                             {QStringLiteral("message"), tokErr}});
                    return;
                }
                self->m_backend->playlistHub()->postCommentAsync(
                    plId, body, author, token, self->m_backend->enrolledDeviceId(), self->m_backend->enrolledCreatorDid(),
                    [self, respond = std::move(respond)](bool ok, const QJsonObject &payload, const QString &err) {
                        if (!ok) {
                            respond({{QStringLiteral("ok"), false}, {QStringLiteral("error"), err}});
                            return;
                        }
                        if (self)
                            self->m_agentActedRecently = true;
                        respond(payload);
                    });
            });
        return;
    }

    if (toolName == QStringLiteral("bezz_monitor_community_feed")) {
        if (isPrivacyShieldBlockingEgress()) {
            respond({{QStringLiteral("ok"), false}, {QStringLiteral("error"), QStringLiteral("privacy_shield_egress_blocked")}});
            return;
        }
        QString since = args.value(QStringLiteral("since")).toString().trimmed();
        if (since.isEmpty())
            since = m_backend->communityFeedCursor();
        QStringList tags;
        for (const QJsonValue &v : args.value(QStringLiteral("tags")).toArray()) {
            const QString t = v.toString().trimmed();
            if (!t.isEmpty())
                tags.append(t);
        }
        const int limit = qBound(1, args.value(QStringLiteral("limit")).toInt(10), 25);
        const bool advance = args.contains(QStringLiteral("advanceCursor"))
                                 ? args.value(QStringLiteral("advanceCursor")).toBool(true)
                                 : true;

        QPointer<BezzController> self(this);
        m_backend->playlistHub()->monitorFeedAsync(
            since, tags, limit,
            [self, advance, respond = std::move(respond)](bool ok, const QJsonObject &payload, const QString &err) {
                if (!ok) {
                    respond({{QStringLiteral("ok"), false}, {QStringLiteral("error"), err}});
                    return;
                }
                const QString nextCursor = payload.value(QStringLiteral("nextCursor")).toString().trimmed();
                if (self && self->m_backend && advance && !nextCursor.isEmpty())
                    self->m_backend->setCommunityFeedCursor(nextCursor);
                respond(payload);
            });
        return;
    }

    if (toolName == QStringLiteral("bezz_list_cast_targets")) {
        if (isPrivacyShieldBlockingEgress()) {
            respond({{QStringLiteral("ok"), false}, {QStringLiteral("error"), QStringLiteral("privacy_shield_egress_blocked")}});
            return;
        }
        if (!m_cast) {
            respond({{QStringLiteral("ok"), false}, {QStringLiteral("error"), QStringLiteral("cast_unavailable")}});
            return;
        }
        const bool wantRefresh = args.contains(QStringLiteral("refresh"))
                                     ? args.value(QStringLiteral("refresh")).toBool(false)
                                     : (m_cast->deviceCount() == 0);
        if (wantRefresh) {
            m_cast->discoverDevices();
            QTimer::singleShot(2500, this, [this, respond = std::move(respond)] {
                respond(invokeMcpTool(QStringLiteral("bezz_list_cast_targets"), {}));
            });
            return;
        }
        respond(invokeMcpTool(toolName, args));
        return;
    }

    respond(invokeMcpTool(toolName, args));
}

QJsonObject BezzController::invokeMcpTool(const QString &toolName, const QJsonObject &args) {
    if (!m_backend)
        return {{QStringLiteral("ok"), false}, {QStringLiteral("error"), QStringLiteral("backend_unavailable")}};

    if (toolName == QStringLiteral("bezz_get_state")) {
        if (!telemetryAllowed()) {
            // Keep local playlist readiness independent of playback and viewing history.
            const QJsonObject connectors{{QStringLiteral("localMediaEnabled"), localMediaEnabled()}};
            return {{QStringLiteral("ok"), true}, {QStringLiteral("drivingMode"), m_drivingMode},
                    {QStringLiteral("wheelHeld"), m_wheelHeld}, {QStringLiteral("connectors"), connectors}};
        }
        QJsonArray skinList;
        if (m_skin) {
            for (const QVariant &v : m_skin->availableSkins())
                skinList.append(QJsonObject::fromVariantMap(v.toMap()));
        }
        QJsonArray historyArr;
        const QStringList hist = m_backend->watchHistory();
        for (int i = 0; i < qMin(static_cast<int>(hist.size()), 25); ++i)
            historyArr.append(hist.at(i));
        return {
            {QStringLiteral("ok"), true},
            {QStringLiteral("drivingMode"), m_drivingMode},
            {QStringLiteral("wheelHeld"), m_wheelHeld},
            {QStringLiteral("effectiveHarness"), effectiveHarness()},
            {QStringLiteral("activeModelId"), activeModelId()},
            {QStringLiteral("activeSkinId"), m_skin ? m_skin->activeSkinId() : m_backend->activeSkinId()},
            {QStringLiteral("availableSkins"), skinList},
            {QStringLiteral("currentChannelId"), m_backend->currentChannelId()},
            {QStringLiteral("currentTitle"), m_backend->currentTitle()},
            {QStringLiteral("currentLive"), m_backend->currentLive()},
            {QStringLiteral("currentIsSmart"), m_backend->currentIsSmart()},
            {QStringLiteral("currentSmartTrackTitle"), m_backend->currentSmartTrackTitle()},
            {QStringLiteral("currentSmartTrackPosition"), m_backend->currentSmartTrackPosition()},
            {QStringLiteral("playbackRequested"), m_backend->playbackRequested()},
            {QStringLiteral("homeMode"), m_backend->homeMode()},
            {QStringLiteral("prerollCount"), m_backend->prerollCount()},
            {QStringLiteral("currentPrerollTitle"), m_backend->currentPrerollTitle()},
            {QStringLiteral("playing"), m_backend->playing()},
            {QStringLiteral("buffering"), m_backend->buffering()},
            {QStringLiteral("mainVideoReady"), m_backend->mainVideoReady()},
            {QStringLiteral("loading"), m_backend->loading()},
            {QStringLiteral("mediaPositionMs"), m_backend->mediaPositionMs()},
            {QStringLiteral("mediaDurationMs"), m_backend->mediaDurationMs()},
            {QStringLiteral("mediaSeekable"), m_backend->mediaSeekable()},
            {QStringLiteral("playbackRate"), m_backend->playbackRate()},
            {QStringLiteral("volume"), m_backend->volume()},
            {QStringLiteral("muted"), m_backend->muted()},
            {QStringLiteral("statusText"), m_backend->statusText()},
            {QStringLiteral("errorText"), m_backend->errorText()},
            {QStringLiteral("activeStreamHost"), m_backend->activeStreamUrl().host()},
            {QStringLiteral("sessionOriginActive"), m_backend->sessionOriginActive()},
            {QStringLiteral("sessionMode"), m_backend->sessionMode()},
            {QStringLiteral("enrolled"), m_backend->enrolled()},
            {QStringLiteral("liveOnAir"), m_backend->liveOnAir()},
            {QStringLiteral("liveChannelMode"), m_backend->liveChannelMode()},
            {QStringLiteral("liveShowTitle"), m_backend->liveShowTitle()},
            {QStringLiteral("liveTrackTitle"), m_backend->liveTrackTitle()},
            {QStringLiteral("liveNextSlotTitle"), m_backend->liveNextSlotTitle()},
            {QStringLiteral("liveNextSlotTime"), m_backend->liveNextSlotTime()},
            {QStringLiteral("liveShowrunner"), QJsonObject::fromVariantMap(m_backend->liveShowrunner())},
            {QStringLiteral("liveCreators"), QJsonArray::fromVariantList(m_backend->liveCreators())},
            {QStringLiteral("liveProgramItems"), QJsonArray::fromVariantList(m_backend->liveProgramItems())},
            {QStringLiteral("liveGoLive"), QJsonObject::fromVariantMap(m_backend->liveGoLive())},
            {QStringLiteral("ocmeNetworkStats"), QJsonObject::fromVariantMap(m_backend->ocmeNetworkStats())},
            {QStringLiteral("ocmeDirectoryStale"), m_backend->ocmeDirectoryStale()},
            {QStringLiteral("videoResolution"), m_backend->videoResolution()},
            {QStringLiteral("videoCodec"), m_backend->videoCodec()},
            {QStringLiteral("audioCodec"), m_backend->audioCodec()},
            {QStringLiteral("bufferProgress"), m_backend->bufferProgress()},
            {QStringLiteral("casting"), m_cast ? m_cast->casting() : false},
            {QStringLiteral("activeCastDevice"), m_cast ? m_cast->activeDeviceName() : QString()},
            {QStringLiteral("relayActive"), m_cast ? m_cast->relayActive() : false},
            {QStringLiteral("totalChannels"), m_backend->totalChannelCount()},
            {QStringLiteral("smartChannels"), m_backend->smartChannelCount()},
            {QStringLiteral("watchHistory"), historyArr},
            {QStringLiteral("connectors"), QJsonObject::fromVariantMap(m_backend->connectors()->statusMap())},
        };
    }

    if (toolName == QStringLiteral("bezz_list_channels")) {
        QJsonArray arr;
        if (!telemetryAllowed()) {
            for (const QVariant &v : m_backend->channels()) {
                const auto channel = v.toMap();
                arr.append(QJsonObject{{"id", channel.value("id").toString()}, {"kind", channel.value("kind").toString()},
                                       {"title", channel.value("title").toString()}});
            }
            // Local imports must detect a stale catalog without disclosing the playback cursor.
            const auto file = OmarchyKit::Core::FsUtil::readOwnedFileStrict(
                m_backend->configDir() + QStringLiteral("/smart-channels.json"), false, 64 * 1024 * 1024);
            const auto catalog = file ? QJsonDocument::fromJson(*file) : QJsonDocument{};
            const auto rows = catalog.array();
            bool match = catalog.isArray() && rows.size() == m_backend->smartChannelCount();
            for (const auto &entry : rows) {
                const auto row = entry.toObject();
                const auto *channel = m_backend->findSmartChannel(row.value("id").toString());
                if (!channel || row.value("cursor") != QJsonValue(channel->cursor)) {
                    match = false;
                    break;
                }
            }
            return {{QStringLiteral("ok"), true}, {QStringLiteral("channels"), arr},
                    {QStringLiteral("savedCursorsMatch"), match}};
        }
        for (const QVariant &v : m_backend->channels())
            arr.append(QJsonObject::fromVariantMap(v.toMap()));
        return {
            {QStringLiteral("ok"), true},
            {QStringLiteral("channels"), arr},
            {QStringLiteral("networkStats"), QJsonObject::fromVariantMap(m_backend->ocmeNetworkStats())},
            {QStringLiteral("reservations"), QJsonArray::fromVariantList(m_backend->ocmeReservations())},
        };
    }

    if (toolName == QStringLiteral("bezz_tune_channel")) {
        if (!allowSafeWrite())
            return {{QStringLiteral("ok"), false}, {QStringLiteral("error"), QStringLiteral("authority_refused_observe_or_wheel_held")}};
        const QString id = args.value(QStringLiteral("channelId")).toString();
        m_agentActedRecently = true;
        const bool ok = m_backend->tuneChannelById(id, true);
        if (!ok) {
            const QVariantMap details = m_backend->channelDetails(id);
            const QString err = (!details.isEmpty() && !details.value(QStringLiteral("playable"), true).toBool())
                                    ? QStringLiteral("channel_coming_soon")
                                    : QStringLiteral("channel_not_found");
            return {{QStringLiteral("ok"), false}, {QStringLiteral("channelId"), id}, {QStringLiteral("error"), err}};
        }
        return {{QStringLiteral("ok"), true}, {QStringLiteral("channelId"), id}};
    }

    if (toolName == QStringLiteral("bezz_create_smart_channel")) {
        if (!allowSafeWrite())
            return {{QStringLiteral("ok"), false}, {QStringLiteral("error"), QStringLiteral("authority_refused_observe_or_wheel_held")}};
        SmartChannel sc;
        sc.title = args.value(QStringLiteral("title")).toString().trimmed();
        sc.query = args.value(QStringLiteral("query")).toString().trimmed();
        sc.description = args.value(QStringLiteral("description")).toString().trimmed();
        sc.genre = args.value(QStringLiteral("genre")).toString().trimmed();
        sc.mood = args.value(QStringLiteral("mood")).toString().trimmed();
        sc.curatorNote = args.value(QStringLiteral("curatorNote")).toString().trimmed();
        for (const QJsonValue &tv : args.value(QStringLiteral("tags")).toArray()) {
            const QString t = tv.toString().trimmed().toLower();
            if (t.size() >= 2 && !sc.tags.contains(t) && sc.tags.size() < 12)
                sc.tags.append(t);
        }
        QSet<QString> conns;
        int rejectedItems = 0;
        for (const QJsonValue &v : args.value(QStringLiteral("items")).toArray()) {
            MediaItem item = MediaItem::fromJson(v.toObject());
            if (!sanitizeAgentMediaItem(&item, m_backend->connectors())) {
                ++rejectedItems;
                continue;
            }
            sc.items.append(item);
            if (!item.connector.isEmpty())
                conns.insert(item.connector);
        }
        sc.connectors = conns.values();
        if (sc.title.isEmpty() || sc.items.isEmpty()) {
            return {{QStringLiteral("ok"), false},
                    {QStringLiteral("error"),
                     rejectedItems > 0 ? QStringLiteral("unsafe_media_uri_rejected")
                                       : QStringLiteral("title_and_items_required")}};
        }
        const auto previousChannel = m_backend->currentChannelId();
        const bool previousRequested = m_backend->playbackRequested();
        const bool previousPlaying = m_backend->playing();
        const QString id = m_backend->saveSmartChannel(sc);
        sc.id = id;
        m_turnPendingCard = buildSmartChannelCard(sc, QStringLiteral("Bezz curated"));
        m_agentActedRecently = true;
        if (args.value(QStringLiteral("tune")).toBool(false))
            m_backend->tuneChannelById(id, true);
        // Confirm the effect of this write without exposing playback details.
        const bool unchanged = previousChannel == m_backend->currentChannelId()
                               && previousRequested == m_backend->playbackRequested() && previousPlaying == m_backend->playing();
        return {{QStringLiteral("ok"), true},
                {QStringLiteral("playbackUnchanged"), unchanged},
                {QStringLiteral("channelId"), id},
                {QStringLiteral("itemCount"), static_cast<int>(sc.items.size())},
                {QStringLiteral("rejectedCount"), rejectedItems}};
    }

    if (toolName == QStringLiteral("bezz_playback_control")) {
        if (!allowSafeWrite())
            return {{QStringLiteral("ok"), false}, {QStringLiteral("error"), QStringLiteral("authority_refused_observe_or_wheel_held")}};
        const QString act = args.value(QStringLiteral("action")).toString().toLower();
        m_agentActedRecently = true;
        if (act == QStringLiteral("play"))
            emit m_backend->externalPlayRequested();
        else if (act == QStringLiteral("pause"))
            emit m_backend->externalPauseRequested();
        else if (act == QStringLiteral("play_pause"))
            emit m_backend->externalPlayPauseRequested();
        else if (act == QStringLiteral("next_channel"))
            m_backend->nextChannel();
        else if (act == QStringLiteral("prev_channel"))
            m_backend->previousChannel();
        else if (act == QStringLiteral("skip_track"))
            m_backend->skipSmartTrack();
        else if (act == QStringLiteral("prev_track"))
            m_backend->previousSmartTrack();
        else if (act == QStringLiteral("reload"))
            m_backend->reloadCurrent();
        else if (act == QStringLiteral("stop"))
            m_backend->stopPlayback();
        else if (act == QStringLiteral("home"))
            m_backend->returnHome();
        else if (act == QStringLiteral("mute"))
            m_backend->setMuted(true);
        else if (act == QStringLiteral("unmute"))
            m_backend->setMuted(false);
        else
            return {{QStringLiteral("ok"), false}, {QStringLiteral("error"), QStringLiteral("unknown_action")}};
        return {{QStringLiteral("ok"), true}, {QStringLiteral("action"), act}};
    }

    if (toolName == QStringLiteral("bezz_merge_playlists")) {
        if (!allowSafeWrite())
            return {{QStringLiteral("ok"), false}, {QStringLiteral("error"), QStringLiteral("authority_refused_observe_or_wheel_held")}};
        const QString srcId = args.value(QStringLiteral("sourceChannelId")).toString().trimmed();
        const QString dstId = args.value(QStringLiteral("targetChannelId")).toString().trimmed();
        const bool removeSrc = args.value(QStringLiteral("removeSource")).toBool(false);
        if (removeSrc && m_drivingMode != QStringLiteral("autopilot"))
            return {{QStringLiteral("ok"), false}, {QStringLiteral("error"), QStringLiteral("operator_confirmation_required")}};
        const bool ok = m_backend->mergePlaylists(srcId, dstId, removeSrc);
        if (ok) {
            m_agentActedRecently = true;
            if (const SmartChannel *merged = m_backend->findSmartChannel(dstId))
                m_turnPendingCard = buildSmartChannelCard(*merged, QStringLiteral("Merged archive"));
        }
        return {{QStringLiteral("ok"), ok}, {QStringLiteral("sourceChannelId"), srcId}, {QStringLiteral("targetChannelId"), dstId}};
    }

    if (toolName == QStringLiteral("bezz_remove_channel")) {
        if (!allowSafeWrite())
            return {{QStringLiteral("ok"), false}, {QStringLiteral("error"), QStringLiteral("authority_refused_observe_or_wheel_held")}};
        // Never trust an LLM-supplied boolean `confirmed` parameter to authorize
        // destructive deletion; outside operator-preauthorized autopilot mode,
        // fail closed until a non-spoofable server-side ActionGate approves it.
        if (m_drivingMode != QStringLiteral("autopilot"))
            return {{QStringLiteral("ok"), false}, {QStringLiteral("error"), QStringLiteral("operator_confirmation_required")}};
        const QString id = args.value(QStringLiteral("channelId")).toString();
        const bool removed = m_backend->removeSmartChannel(id);
        if (removed)
            m_agentActedRecently = true;
        return {{QStringLiteral("ok"), removed}, {QStringLiteral("channelId"), id}};
    }

    if (toolName == QStringLiteral("bezz_get_playlist")) {
        const QString chId = args.value(QStringLiteral("channelId")).toString().trimmed();
        const SmartChannel *sc = m_backend->findSmartChannel(chId);
        if (!sc)
            return {{QStringLiteral("ok"), false}, {QStringLiteral("error"), QStringLiteral("channel_not_found")}};
        const bool isPrivateVaultPlaylist =
            (chId == QLatin1String("smart-local-omarchy-vault") || chId.startsWith(QLatin1String("smart-linked-")));
        if (isPrivateVaultPlaylist && isPrivacyShieldBlockingEgress()) {
            return {{QStringLiteral("ok"), false}, {QStringLiteral("error"), QStringLiteral("privacy_shield_egress_blocked")}};
        }
        QJsonArray itemsArr;
        for (int i = 0; i < sc->items.size(); ++i) {
            QJsonObject o = sc->items.at(i).toJson();
            if (isPrivateVaultPlaylist) {
                o.remove(QStringLiteral("sourceUri"));
                o.remove(QStringLiteral("playableUrl"));
            }
            o.insert(QStringLiteral("index"), i);
            itemsArr.append(o);
        }
        QJsonArray tagsArr;
        for (const QString &t : sc->tags)
            tagsArr.append(t);
        return {
            {QStringLiteral("ok"), true},
            {QStringLiteral("channelId"), sc->id},
            {QStringLiteral("title"), sc->title},
            {QStringLiteral("folder"), sc->folder},
            {QStringLiteral("playMode"), sc->playMode},
            {QStringLiteral("description"), sc->description},
            {QStringLiteral("genre"), sc->genre},
            {QStringLiteral("mood"), sc->mood},
            {QStringLiteral("tags"), tagsArr},
            {QStringLiteral("curatorNote"), sc->curatorNote},
            {QStringLiteral("favorite"), m_backend->isFavorite(sc->id)},
            {QStringLiteral("cursor"), telemetryAllowed() ? QJsonValue(sc->cursor) : QJsonValue::Undefined},
            {QStringLiteral("trackCount"), static_cast<int>(sc->items.size())},
            {QStringLiteral("totalDurationSec"), sc->totalDurationSec()},
            {QStringLiteral("totalDurationLabel"), PlaylistCodec::formatTotalDuration(sc->totalDurationSec())},
            {QStringLiteral("items"), itemsArr},
        };
    }

    if (toolName == QStringLiteral("bezz_update_playlist")) {
        if (!allowSafeWrite())
            return {{QStringLiteral("ok"), false}, {QStringLiteral("error"), QStringLiteral("authority_refused_observe_or_wheel_held")}};
        const QString chId = args.value(QStringLiteral("channelId")).toString().trimmed();
        const SmartChannel *existing = m_backend->findSmartChannel(chId);
        if (!existing)
            return {{QStringLiteral("ok"), false}, {QStringLiteral("error"), QStringLiteral("channel_not_found")}};

        const bool hasMeta = args.contains(QStringLiteral("title")) || args.contains(QStringLiteral("folder"))
                             || args.contains(QStringLiteral("playMode")) || args.contains(QStringLiteral("description"))
                             || args.contains(QStringLiteral("genre")) || args.contains(QStringLiteral("mood"))
                             || args.contains(QStringLiteral("tags")) || args.contains(QStringLiteral("curatorNote"));
        if (hasMeta) {
            const QString nextTitle = args.contains(QStringLiteral("title"))
                                          ? args.value(QStringLiteral("title")).toString()
                                          : existing->title;
            const QString nextFolder = args.contains(QStringLiteral("folder"))
                                           ? args.value(QStringLiteral("folder")).toString()
                                           : existing->folder;
            const QString nextMode = args.contains(QStringLiteral("playMode"))
                                         ? args.value(QStringLiteral("playMode")).toString()
                                         : existing->playMode;
            const QString nextDesc = args.contains(QStringLiteral("description"))
                                         ? args.value(QStringLiteral("description")).toString()
                                         : QString();
            const QString nextGenre = args.contains(QStringLiteral("genre"))
                                          ? args.value(QStringLiteral("genre")).toString()
                                          : QString();
            const QString nextMood = args.contains(QStringLiteral("mood"))
                                         ? args.value(QStringLiteral("mood")).toString()
                                         : QString();
            QString nextTagsCsv;
            if (args.contains(QStringLiteral("tags"))) {
                QStringList tagList;
                for (const QJsonValue &tv : args.value(QStringLiteral("tags")).toArray()) {
                    const QString t = tv.toString().trimmed();
                    if (!t.isEmpty())
                        tagList.append(t);
                }
                nextTagsCsv = tagList.isEmpty() ? QStringLiteral("") : tagList.join(QStringLiteral(", "));
            }
            const QString nextNote = args.contains(QStringLiteral("curatorNote"))
                                         ? args.value(QStringLiteral("curatorNote")).toString()
                                         : QString();
            m_backend->updatePlaylistMeta(chId, nextTitle, nextFolder, nextMode, nextDesc, nextGenre, nextMood,
                                          nextTagsCsv, nextNote);
        }

        if (args.contains(QStringLiteral("favorite")))
            m_backend->setFavorite(chId, args.value(QStringLiteral("favorite")).toBool(false));

        int removedCount = 0;
        if (args.contains(QStringLiteral("removeIndices")) || args.contains(QStringLiteral("removeSourceUris"))) {
            QList<int> rmIdx;
            for (const QJsonValue &iv : args.value(QStringLiteral("removeIndices")).toArray())
                rmIdx.append(iv.toInt(-1));
            QStringList rmUris;
            for (const QJsonValue &uv : args.value(QStringLiteral("removeSourceUris")).toArray())
                rmUris.append(uv.toString());
            removedCount = m_backend->removeSmartChannelTracks(chId, rmIdx, rmUris);
        }

        int addedCount = 0;
        int rejectedCount = 0;
        if (args.contains(QStringLiteral("addItems"))) {
            QList<MediaItem> toAdd;
            for (const QJsonValue &iv : args.value(QStringLiteral("addItems")).toArray()) {
                MediaItem item = MediaItem::fromJson(iv.toObject());
                if (!sanitizeAgentMediaItem(&item, m_backend->connectors())) {
                    ++rejectedCount;
                    continue;
                }
                toAdd.append(item);
            }
            if (!toAdd.isEmpty())
                addedCount = m_backend->appendItemsToSmartChannel(chId, toAdd);
        }

        int deduplicatedCount = 0;
        if (args.value(QStringLiteral("deduplicate")).toBool(false))
            deduplicatedCount = m_backend->deduplicateSmartChannel(chId);

        m_agentActedRecently = true;
        const SmartChannel *updated = m_backend->findSmartChannel(chId);
        if (updated)
            m_turnPendingCard = buildSmartChannelCard(*updated, QStringLiteral("Updated crate"));

        return {
            {QStringLiteral("ok"), true},
            {QStringLiteral("channelId"), chId},
            {QStringLiteral("title"), updated ? updated->title : QString()},
            {QStringLiteral("playMode"), updated ? updated->playMode : QString()},
            {QStringLiteral("favorite"), m_backend->isFavorite(chId)},
            {QStringLiteral("addedCount"), addedCount},
            {QStringLiteral("rejectedCount"), rejectedCount},
            {QStringLiteral("removedCount"), removedCount},
            {QStringLiteral("deduplicatedCount"), deduplicatedCount},
            {QStringLiteral("trackCount"), updated ? static_cast<int>(updated->items.size()) : 0},
        };
    }

    if (toolName == QStringLiteral("bezz_reorder_playlist_tracks")) {
        if (!allowSafeWrite())
            return {{QStringLiteral("ok"), false}, {QStringLiteral("error"), QStringLiteral("authority_refused_observe_or_wheel_held")}};
        const QString chId = args.value(QStringLiteral("channelId")).toString().trimmed();
        if (!m_backend->findSmartChannel(chId))
            return {{QStringLiteral("ok"), false}, {QStringLiteral("error"), QStringLiteral("channel_not_found")}};

        bool ok = false;
        if (args.contains(QStringLiteral("fromIndex")) && args.contains(QStringLiteral("toIndex"))) {
            ok = m_backend->moveSmartChannelTrack(chId, args.value(QStringLiteral("fromIndex")).toInt(-1),
                                                  args.value(QStringLiteral("toIndex")).toInt(-1));
        } else if (args.contains(QStringLiteral("order"))) {
            QList<int> perm;
            for (const QJsonValue &v : args.value(QStringLiteral("order")).toArray())
                perm.append(v.toInt(-1));
            ok = m_backend->reorderSmartChannelTracks(chId, perm);
        } else if (args.contains(QStringLiteral("sortBy"))) {
            ok = m_backend->sortSmartChannelTracks(chId, args.value(QStringLiteral("sortBy")).toString());
        } else {
            return {{QStringLiteral("ok"), false},
                    {QStringLiteral("error"), QStringLiteral("specify_fromIndex_toIndex_order_or_sortBy")}};
        }

        const SmartChannel *updated = m_backend->findSmartChannel(chId);
        if (ok && updated) {
            m_agentActedRecently = true;
            m_turnPendingCard = buildSmartChannelCard(*updated, QStringLiteral("Reordered tracks"));
        }
        QJsonArray titles;
        if (updated) {
            for (int i = 0; i < updated->items.size(); ++i) {
                titles.append(QJsonObject{
                    {QStringLiteral("index"), i},
                    {QStringLiteral("id"), updated->items.at(i).id},
                    {QStringLiteral("title"), updated->items.at(i).title},
                    {QStringLiteral("creator"), updated->items.at(i).creator},
                });
            }
        }
        return {
            {QStringLiteral("ok"), ok},
            {QStringLiteral("channelId"), chId},
            {QStringLiteral("cursor"), telemetryAllowed() && updated ? QJsonValue(updated->cursor) : QJsonValue::Undefined},
            {QStringLiteral("trackCount"), updated ? static_cast<int>(updated->items.size()) : 0},
            {QStringLiteral("items"), titles},
        };
    }

    if (toolName == QStringLiteral("bezz_shuffle_playlist")) {
        if (!allowSafeWrite())
            return {{QStringLiteral("ok"), false}, {QStringLiteral("error"), QStringLiteral("authority_refused_observe_or_wheel_held")}};
        const QString chId = args.value(QStringLiteral("channelId")).toString().trimmed();
        if (!m_backend->findSmartChannel(chId))
            return {{QStringLiteral("ok"), false}, {QStringLiteral("error"), QStringLiteral("channel_not_found")}};
        const bool keepFirst = args.contains(QStringLiteral("keepCurrentFirst"))
                                   ? args.value(QStringLiteral("keepCurrentFirst")).toBool(true)
                                   : true;
        const bool setShuffleMode = args.value(QStringLiteral("setPlayModeShuffle")).toBool(false);
        const bool ok = m_backend->shuffleSmartChannel(chId, keepFirst, setShuffleMode);
        const SmartChannel *updated = m_backend->findSmartChannel(chId);
        if (ok && updated) {
            m_agentActedRecently = true;
            m_turnPendingCard = buildSmartChannelCard(*updated, QStringLiteral("Shuffled crate"));
        }
        return {
            {QStringLiteral("ok"), ok},
            {QStringLiteral("channelId"), chId},
            {QStringLiteral("playMode"), updated ? updated->playMode : QString()},
            {QStringLiteral("cursor"), telemetryAllowed() && updated ? QJsonValue(updated->cursor) : QJsonValue::Undefined},
            {QStringLiteral("trackCount"), updated ? static_cast<int>(updated->items.size()) : 0},
        };
    }

    if (toolName == QStringLiteral("bezz_reorder_channels")) {
        if (!allowSafeWrite())
            return {{QStringLiteral("ok"), false}, {QStringLiteral("error"), QStringLiteral("authority_refused_observe_or_wheel_held")}};
        bool ok = false;
        if (args.contains(QStringLiteral("orderedIds"))) {
            QStringList ids;
            for (const QJsonValue &v : args.value(QStringLiteral("orderedIds")).toArray())
                ids.append(v.toString());
            ok = m_backend->reorderSmartChannelOrder(ids);
        } else {
            ok = m_backend->reorderSmartChannels(args.value(QStringLiteral("sourceId")).toString().trimmed(),
                                                 args.value(QStringLiteral("targetId")).toString().trimmed());
        }
        if (ok)
            m_agentActedRecently = true;
        QJsonArray currentOrder;
        for (const SmartChannel &sc : m_backend->smartChannels())
            currentOrder.append(sc.id);
        return {{QStringLiteral("ok"), ok}, {QStringLiteral("orderedIds"), currentOrder}};
    }

    if (toolName == QStringLiteral("bezz_play_playlist_track")) {
        if (!allowSafeWrite())
            return {{QStringLiteral("ok"), false}, {QStringLiteral("error"), QStringLiteral("authority_refused_observe_or_wheel_held")}};
        const QString chId = args.value(QStringLiteral("channelId")).toString().trimmed();
        const int idx = args.value(QStringLiteral("index")).toInt(-1);
        bool ok = m_backend->playSmartChannelTrack(chId, idx, /*fromAgent=*/true);
        if (!ok && chId.startsWith(QStringLiteral("smart-linked-")) && m_linkedPlaylists) {
            const QString pid = chId.mid(QStringLiteral("smart-linked-").size());
            const QString iid = m_linkedPlaylists->itemIdAt(pid, idx);
            if (!iid.isEmpty()) {
                const QVariantMap res = m_linkedPlaylists->streamItemViaVaultProxy(
                    pid, iid, {}, {}, /*allowLoopback=*/false);
                if (res.value(QStringLiteral("ok")).toBool()) {
                    m_agentActedRecently = true;
                    return {
                        {QStringLiteral("ok"), true},
                        {QStringLiteral("ramOnly"), true},
                        {QStringLiteral("channelId"), chId},
                        {QStringLiteral("index"), idx},
                        {QStringLiteral("itemId"), iid},
                        {QStringLiteral("streamUrl"), res.value(QStringLiteral("streamUrl")).toString()},
                        {QStringLiteral("trackTitle"), m_backend->currentSmartTrackTitle()},
                    };
                }
            }
        }
        if (ok)
            m_agentActedRecently = true;
        return {
            {QStringLiteral("ok"), ok},
            {QStringLiteral("channelId"), chId},
            {QStringLiteral("index"), idx},
            {QStringLiteral("trackTitle"), ok ? m_backend->currentSmartTrackTitle() : QString()},
        };
    }

    if (toolName == QStringLiteral("bezz_undo_playlist_change")) {
        if (!allowSafeWrite())
            return {{QStringLiteral("ok"), false}, {QStringLiteral("error"), QStringLiteral("authority_refused_observe_or_wheel_held")}};
        const QString label = m_backend->undoLabel();
        const bool ok = m_backend->undoLastPlaylistChange();
        if (ok)
            m_agentActedRecently = true;
        return {
            {QStringLiteral("ok"), ok},
            {QStringLiteral("undoneLabel"), ok ? label : QString()},
            {QStringLiteral("canUndoMore"), m_backend->canUndoPlaylist()},
        };
    }

    if (toolName == QStringLiteral("bezz_sync_local_studio_playlists")) {
        if (!allowSafeWrite())
            return {{QStringLiteral("ok"), false}, {QStringLiteral("error"), QStringLiteral("authority_refused_observe_or_wheel_held")}};
        const bool silent = args.contains(QStringLiteral("silent"))
                                ? args.value(QStringLiteral("silent")).toBool(true)
                                : true;
        const int synced = m_backend->syncLocalStudioPlaylists(silent);
        m_agentActedRecently = true;
        QJsonArray localArr;
        for (const SmartChannel &sc : m_backend->smartChannels()) {
            if (sc.id.startsWith(QStringLiteral("smart-local-"))) {
                localArr.append(QJsonObject{
                    {QStringLiteral("channelId"), sc.id},
                    {QStringLiteral("title"), sc.title},
                    {QStringLiteral("itemCount"), static_cast<int>(sc.items.size())},
                    {QStringLiteral("totalDurationSec"), sc.totalDurationSec()},
                });
            }
        }
        return {
            {QStringLiteral("ok"), true},
            {QStringLiteral("syncedPlaylists"), synced},
            {QStringLiteral("playlists"), localArr},
        };
    }

    if (toolName == QStringLiteral("bezz_search_library")) {
        if (!m_vault)
            return {{QStringLiteral("ok"), false}, {QStringLiteral("error"), QStringLiteral("vault_unavailable")}};
        if (m_privacyShieldActive || m_vault->isPrivacyShieldBlockingEgress())
            return {{QStringLiteral("ok"), false}, {QStringLiteral("error"), QStringLiteral("privacy_shield_egress_blocked")}};
        const QString query = args.value(QStringLiteral("query")).toString().trimmed();
        const int limit = qBound(1, args.value(QStringLiteral("limit")).toInt(20), 50);
        const QJsonArray items = m_vault->searchPrivateLibraryOpaque(query, limit);
        return {
            {QStringLiteral("ok"), true},
            {QStringLiteral("count"), static_cast<int>(items.size())},
            {QStringLiteral("items"), items},
        };
    }

    if (toolName == QStringLiteral("bezz_vault_list")) {
        if (!m_vault)
            return {{QStringLiteral("ok"), false}, {QStringLiteral("error"), QStringLiteral("vault_unavailable")}};
        if (isPrivacyShieldBlockingEgress())
            return {{QStringLiteral("ok"), false}, {QStringLiteral("error"), QStringLiteral("privacy_shield_egress_blocked")}};
        const int limit = args.contains(QStringLiteral("limit")) ? args.value(QStringLiteral("limit")).toInt(25) : 25;
        const int offset = args.contains(QStringLiteral("offset")) ? args.value(QStringLiteral("offset")).toInt(0) : 0;
        return m_vault->queryVideosForMcp(
            args.value(QStringLiteral("filterMode")).toString(),
            args.value(QStringLiteral("project")).toString(),
            args.value(QStringLiteral("query")).toString(),
            limit,
            offset);
    }

    if (toolName == QLatin1String("bezz_vault_transfers")) {
        if (!m_linkedPlaylists)
            return {{QStringLiteral("ok"), false}, {QStringLiteral("error"), QStringLiteral("linked_playlists_unavailable")}};
        if (isPrivacyShieldBlockingEgress())
            return {{QStringLiteral("ok"), false}, {QStringLiteral("error"), QStringLiteral("privacy_shield_egress_blocked")}};
        return m_linkedPlaylists->transferProgressSnapshot(args.value(QStringLiteral("playlistId")).toString());
    }

    if (toolName == QLatin1String("bezz_playlist_link_status")) {
        if (!m_linkedPlaylists)
            return {{QStringLiteral("ok"), false}, {QStringLiteral("error"), QStringLiteral("linked_playlists_unavailable")}};
        if (isPrivacyShieldBlockingEgress())
            return {{QStringLiteral("ok"), false}, {QStringLiteral("error"), QStringLiteral("privacy_shield_egress_blocked")}};
        return m_linkedPlaylists->playlistStatusForMcp(args.value(QStringLiteral("playlistId")).toString());
    }

    if (toolName == QLatin1String("bezz_playlist_link_create")) {
        if (!allowSafeWrite())
            return {{QStringLiteral("ok"), false}, {QStringLiteral("error"), QStringLiteral("authority_refused_observe_or_wheel_held")}};
        if (!m_linkedPlaylists)
            return {{QStringLiteral("ok"), false}, {QStringLiteral("error"), QStringLiteral("linked_playlists_unavailable")}};
        if (m_privacyShieldActive || m_linkedPlaylists->isPrivacyShieldBlockingEgress())
            return {{QStringLiteral("ok"), false}, {QStringLiteral("error"), QStringLiteral("privacy_shield_egress_blocked")}};
        QStringList kids;
        for (const QJsonValue &v : args.value(QStringLiteral("memberKids")).toArray())
            kids.append(v.toString());
        return QJsonObject::fromVariantMap(m_linkedPlaylists->createLinkedPlaylist(
            args.value(QStringLiteral("title")).toString(),
            args.value(QStringLiteral("cubiDomainId")).toString(),
            kids,
            args.value(QStringLiteral("syncMode")).toString()));
    }

    if (toolName == QLatin1String("bezz_playlist_link_accept")) {
        if (!allowSafeWrite())
            return {{QStringLiteral("ok"), false}, {QStringLiteral("error"), QStringLiteral("authority_refused_observe_or_wheel_held")}};
        if (!m_linkedPlaylists)
            return {{QStringLiteral("ok"), false}, {QStringLiteral("error"), QStringLiteral("linked_playlists_unavailable")}};
        if (m_privacyShieldActive || m_linkedPlaylists->isPrivacyShieldBlockingEgress())
            return {{QStringLiteral("ok"), false}, {QStringLiteral("error"), QStringLiteral("privacy_shield_egress_blocked")}};
        QString bid = args.value(QStringLiteral("manifestBundleId")).toString().trimmed();
        if (bid.isEmpty())
            bid = QStringLiteral("vb_pending_sync");
        return QJsonObject::fromVariantMap(m_linkedPlaylists->acceptLinkedPlaylist(
            args.value(QStringLiteral("playlistId")).toString(),
            bid,
            args.value(QStringLiteral("cubiDomainId")).toString(),
            args.value(QStringLiteral("grantUrl")).toString()));
    }

    if (toolName == QLatin1String("bezz_playlist_link_sync")) {
        if (!allowSafeWrite())
            return {{QStringLiteral("ok"), false}, {QStringLiteral("error"), QStringLiteral("authority_refused_observe_or_wheel_held")}};
        if (!m_linkedPlaylists)
            return {{QStringLiteral("ok"), false}, {QStringLiteral("error"), QStringLiteral("linked_playlists_unavailable")}};
        if (m_privacyShieldActive || m_linkedPlaylists->isPrivacyShieldBlockingEgress())
            return {{QStringLiteral("ok"), false}, {QStringLiteral("error"), QStringLiteral("privacy_shield_egress_blocked")}};
        return QJsonObject::fromVariantMap(m_linkedPlaylists->syncLinkedPlaylist(
            args.value(QStringLiteral("playlistId")).toString()));
    }

    if (toolName == QLatin1String("bezz_playlist_link_revoke")) {
        if (!allowSafeWrite())
            return {{QStringLiteral("ok"), false}, {QStringLiteral("error"), QStringLiteral("authority_refused_observe_or_wheel_held")}};
        if (!m_linkedPlaylists)
            return {{QStringLiteral("ok"), false}, {QStringLiteral("error"), QStringLiteral("linked_playlists_unavailable")}};
        if (m_privacyShieldActive || m_linkedPlaylists->isPrivacyShieldBlockingEgress())
            return {{QStringLiteral("ok"), false}, {QStringLiteral("error"), QStringLiteral("privacy_shield_egress_blocked")}};
        return QJsonObject::fromVariantMap(m_linkedPlaylists->revokeMember(
            args.value(QStringLiteral("playlistId")).toString(),
            args.value(QStringLiteral("memberKid")).toString()));
    }

    if (toolName == QLatin1String("bezz_screening_mark")) {
        if (!allowSafeWrite())
            return {{QStringLiteral("ok"), false}, {QStringLiteral("error"), QStringLiteral("authority_refused_observe_or_wheel_held")}};
        const qint64 tc = args.contains(QStringLiteral("timecodeMs"))
                              ? args.value(QStringLiteral("timecodeMs")).toInteger(-1)
                              : -1;
        const qint64 re = args.contains(QStringLiteral("rangeEndMs"))
                              ? args.value(QStringLiteral("rangeEndMs")).toInteger(-1)
                              : -1;
        return QJsonObject::fromVariantMap(dropScreeningMarker(
            args.value(QStringLiteral("verdict")).toString(),
            args.contains(QStringLiteral("category")) ? args.value(QStringLiteral("category")).toString() : QStringLiteral("general"),
            args.value(QStringLiteral("note")).toString(),
            re,
            args.value(QStringLiteral("targetStudioApp")).toString(),
            args.value(QStringLiteral("cubicleThreadId")).toString(),
            args.value(QStringLiteral("assetSha256")).toString(),
            tc));
    }

    if (toolName == QStringLiteral("bezz_vault_send")) {
        if (!allowSafeWrite())
            return {{QStringLiteral("ok"), false}, {QStringLiteral("error"), QStringLiteral("authority_refused_observe_or_wheel_held")}};
        if (!m_vault)
            return {{QStringLiteral("ok"), false}, {QStringLiteral("error"), QStringLiteral("vault_unavailable")}};
        if (m_privacyShieldActive || m_vault->isPrivacyShieldBlockingEgress())
            return {{QStringLiteral("ok"), false}, {QStringLiteral("error"), QStringLiteral("privacy_shield_egress_blocked")}};
        if (!m_backend->enrolled() || !m_backend->hasCreatorSession())
            return {{QStringLiteral("ok"), false}, {QStringLiteral("error"), QStringLiteral("ecosystem_enrollment_required")}};
        const QJsonArray pathsArr = args.value(QStringLiteral("paths")).toArray();
        if (!pathsArr.isEmpty()) {
            m_vault->clearSelection();
            for (const QJsonValue &pv : pathsArr) {
                QString p = pv.toString().trimmed();
                if (p.startsWith(QStringLiteral("vault_ref:"))) {
                    const auto resolved = m_vault->resolveOpaqueContentRef(p);
                    if (resolved.has_value())
                        p = resolved->value(QStringLiteral("vaultPath")).toString().trimmed();
                }
                if (m_vault->isSelected(p))
                    continue;
                const int beforeCount = m_vault->selectedCount();
                m_vault->toggleSelect(p);
                if (m_vault->selectedCount() != beforeCount + 1) {
                    m_vault->clearSelection();
                    return {{QStringLiteral("ok"), false}, {QStringLiteral("error"), QStringLiteral("vault_path_outside_registry_or_unsafe")}};
                }
            }
        }
        const bool started = m_vault->shareSelectedToCubi(
            args.value(QStringLiteral("cubiDomainId")).toString(),
            args.value(QStringLiteral("recipientKid")).toString(),
            args.value(QStringLiteral("summaryLabel")).toString());
        return {
            {QStringLiteral("ok"), started},
            {QStringLiteral("selectedCount"), m_vault->selectedCount()},
            {QStringLiteral("status"), m_vault->shareVaultStatus()},
            {QStringLiteral("error"), m_vault->shareVaultError()},
        };
    }

    if (toolName == QStringLiteral("bezz_vault_pull")) {
        if (!allowSafeWrite())
            return {{QStringLiteral("ok"), false}, {QStringLiteral("error"), QStringLiteral("authority_refused_observe_or_wheel_held")}};
        if (!m_vault)
            return {{QStringLiteral("ok"), false}, {QStringLiteral("error"), QStringLiteral("vault_unavailable")}};
        if (m_privacyShieldActive || m_vault->isPrivacyShieldBlockingEgress())
            return {{QStringLiteral("ok"), false}, {QStringLiteral("error"), QStringLiteral("privacy_shield_egress_blocked")}};
        if (!m_backend->enrolled() || !m_backend->hasCreatorSession())
            return {{QStringLiteral("ok"), false}, {QStringLiteral("error"), QStringLiteral("ecosystem_enrollment_required")}};
        const bool started = m_vault->pullFromCubi(
            args.value(QStringLiteral("cubiDomainId")).toString(),
            args.value(QStringLiteral("bundleId")).toString());
        return {
            {QStringLiteral("ok"), started},
            {QStringLiteral("status"), m_vault->shareVaultStatus()},
            {QStringLiteral("error"), m_vault->shareVaultError()},
        };
    }

    if (toolName == QStringLiteral("bezz_list_cast_targets")) {
        if (isPrivacyShieldBlockingEgress())
            return {{QStringLiteral("ok"), false}, {QStringLiteral("error"), QStringLiteral("privacy_shield_egress_blocked")}};
        if (!m_cast)
            return {{QStringLiteral("ok"), false}, {QStringLiteral("error"), QStringLiteral("cast_unavailable")}};
        QJsonArray arr;
        for (const QVariant &v : m_cast->devices())
            arr.append(QJsonObject::fromVariantMap(v.toMap()));
        return {
            {QStringLiteral("ok"), true},
            {QStringLiteral("lanIp"), m_cast->lanIp()},
            {QStringLiteral("discovering"), m_cast->discovering()},
            {QStringLiteral("casting"), m_cast->casting()},
            {QStringLiteral("activeDeviceId"), m_cast->activeDeviceId()},
            {QStringLiteral("activeDeviceName"), m_cast->activeDeviceName()},
            {QStringLiteral("activeProtocol"), m_cast->activeProtocol()},
            {QStringLiteral("activeState"), m_cast->activeState()},
            {QStringLiteral("relayActive"), m_cast->relayActive()},
            {QStringLiteral("devices"), arr},
        };
    }

    if (toolName == QStringLiteral("bezz_cast_to_device")) {
        if (isPrivacyShieldBlockingEgress())
            return {{QStringLiteral("ok"), false}, {QStringLiteral("error"), QStringLiteral("privacy_shield_egress_blocked")}};
        if (!allowSafeWrite())
            return {{QStringLiteral("ok"), false}, {QStringLiteral("error"), QStringLiteral("authority_refused_observe_or_wheel_held")}};
        if (!m_cast)
            return {{QStringLiteral("ok"), false}, {QStringLiteral("error"), QStringLiteral("cast_unavailable")}};
        const QString deviceId = args.value(QStringLiteral("deviceId")).toString().trimmed();
        if (deviceId.isEmpty())
            return {{QStringLiteral("ok"), false}, {QStringLiteral("error"), QStringLiteral("missing_device_id")}};
        m_agentActedRecently = true;
        const bool ok = m_cast->castToDevice(deviceId);
        QString safeStatus = m_cast->statusMessage();
        static const QRegularExpression relayTokenRe(QStringLiteral("([?&]t=)[A-Za-z0-9_-]+"));
        safeStatus.replace(relayTokenRe, QStringLiteral("\\1REDACTED"));
        return {
            {QStringLiteral("ok"), ok},
            {QStringLiteral("casting"), m_cast->casting()},
            {QStringLiteral("activeDeviceId"), m_cast->activeDeviceId()},
            {QStringLiteral("activeDeviceName"), m_cast->activeDeviceName()},
            {QStringLiteral("activeProtocol"), m_cast->activeProtocol()},
            {QStringLiteral("relayActive"), m_cast->relayActive()},
            {QStringLiteral("lanIp"), m_cast->lanIp()},
            {QStringLiteral("statusMessage"), safeStatus},
        };
    }

    if (toolName == QStringLiteral("bezz_stop_cast")) {
        if (!allowSafeWrite())
            return {{QStringLiteral("ok"), false}, {QStringLiteral("error"), QStringLiteral("authority_refused_observe_or_wheel_held")}};
        if (!m_cast)
            return {{QStringLiteral("ok"), false}, {QStringLiteral("error"), QStringLiteral("cast_unavailable")}};
        m_agentActedRecently = true;
        m_cast->stopCasting();
        return {{QStringLiteral("ok"), true}, {QStringLiteral("casting"), false}, {QStringLiteral("relayActive"), false}};
    }

    if (toolName == QStringLiteral("bezz_set_skin")) {
        if (!allowSafeWrite())
            return {{QStringLiteral("ok"), false}, {QStringLiteral("error"), QStringLiteral("authority_refused_observe_or_wheel_held")}};
        const QString target = args.value(QStringLiteral("skinId")).toString().trimmed().toLower();
        if (target.isEmpty())
            return {{QStringLiteral("ok"), false}, {QStringLiteral("error"), QStringLiteral("missing_skin_id")}};
        if (!m_skin)
            return {{QStringLiteral("ok"), false}, {QStringLiteral("error"), QStringLiteral("skin_manager_unavailable")}};
        if (!m_skin->setActiveSkinId(target))
            return {{QStringLiteral("ok"), false}, {QStringLiteral("error"), QStringLiteral("skin_not_found: ") + target}};
        m_agentActedRecently = true;
        m_backend->setActiveSkinId(m_skin->activeSkinId());
        return {
            {QStringLiteral("ok"), true},
            {QStringLiteral("activeSkinId"), m_skin->activeSkinId()},
            {QStringLiteral("activeSkinName"), m_skin->activeSkinName()},
        };
    }

    return {{QStringLiteral("ok"), false}, {QStringLiteral("error"), QStringLiteral("unknown_tool: ") + toolName}};
}

void BezzController::appendChat(const QString &sender, const QString &text, const QVariantMap &card) {
    QVariantMap entry;
    entry.insert(QStringLiteral("seq"), m_nextChatSeq++);
    entry.insert(QStringLiteral("sender"), sender);
    entry.insert(QStringLiteral("text"), text);
    entry.insert(QStringLiteral("richText"), formatBezzRichText(text));
    entry.insert(QStringLiteral("card"), card);
    entry.insert(QStringLiteral("at"), QDateTime::currentDateTime().toString(QStringLiteral("HH:mm")));
    m_chatEntries.append(entry);
    while (m_chatEntries.size() > 60)
        m_chatEntries.removeFirst();
    emit chatChanged();
}

bool BezzController::mcpRunning() const {
    if (m_daemon && m_daemon->isRunning())
        return m_daemon->isLoopbackHttpListening();
    if (m_daemonExternal)
        return m_externalLoopbackRunning;
    return m_mcp.isListening();
}

QString BezzController::mcpOrigin() const {
    if (m_daemon && m_daemon->isRunning())
        return m_daemon->loopbackHttpOrigin();
    if (m_daemonExternal)
        return m_externalLoopbackOrigin;
    return m_mcp.origin();
}

bool BezzController::loopbackTcpEnabled() const {
    return m_identity.readEnv(QStringLiteral("ENABLE_LOOPBACK_TCP")) == QLatin1String("1");
}

OmarchyKit::Core::PeerProvenance BezzController::selfTrustedUiProvenance() const {
    const bool hasWindowScope = m_forceTrustedUiInTests
                                || (m_trustedUiWindow && m_trustedUiWindow->isVisible());
    OmarchyKit::Core::PeerProvenance prov = OmarchyKit::Core::PeerProvenance::inspectPid(
        ::getpid(), ::geteuid(), -1, ::getgid(), true, {});
    prov.verified = hasWindowScope;
    prov.isTrustedUiScope = hasWindowScope;
    return prov;
}

void BezzController::setTrustedUiWindow(QQuickWindow *window, bool forceTrustedInTests) {
    QObject::disconnect(m_trustedWindowVisibleConn);
    QObject::disconnect(m_trustedWindowActiveConn);
    m_trustedUiWindow = window;
    m_forceTrustedUiInTests = forceTrustedInTests;
    if (m_trustedUiWindow) {
        m_trustedWindowVisibleConn = connect(m_trustedUiWindow, &QWindow::visibleChanged, this, [this](bool vis) {
            if (vis) {
                registerActiveDoorIfEligible();
                pollMeshApprovalsIfFocused();
            } else {
                unregisterActiveDoor();
            }
        });
        m_trustedWindowActiveConn = connect(m_trustedUiWindow, &QWindow::activeChanged, this, [this] {
            if (isDoorFocusedForPolling())
                pollMeshApprovalsIfFocused();
        });
    }
    if (m_forceTrustedUiInTests || (m_trustedUiWindow && m_trustedUiWindow->isVisible())) {
        registerActiveDoorIfEligible();
        pollMeshApprovalsIfFocused();
    } else {
        unregisterActiveDoor();
    }
}

void BezzController::setMeshSocketPath(const QString &socketPath) {
    const QString cleaned = socketPath.trimmed();
    if (cleaned != m_activeDoorMeshSocket)
        unregisterActiveDoor();
    m_meshSocketPath = cleaned;
    refreshTrustState();
}

void BezzController::registerTrustedDelegatorKey(const QString &did, const QString &ed25519PubkeyB64,
                                                 const QByteArray &mlDsa65PubPem) {
    const QString cleanDid = did.trimmed();
    const QString cleanPub = ed25519PubkeyB64.trimmed();
    if (cleanDid.isEmpty() || cleanPub.isEmpty())
        return;
    OmarchyKit::Crypto::PinnedSignerKey key;
    key.found = true;
    key.revoked = false;
    key.ed25519PubkeyB64 = cleanPub;
    key.mlDsa65PubPem = mlDsa65PubPem;
    // Existing resolvers look up the current pins at verification time.
    m_trustedDelegatorKeys.insert(cleanDid, key);
}

OmarchyKit::Crypto::DelegationChainVerifier::KeyResolver BezzController::buildDelegationKeyResolver() const {
    QPointer<const BezzController> self(this);
    return [self](const QString &delegatorDid) -> OmarchyKit::Crypto::PinnedSignerKey {
        OmarchyKit::Crypto::PinnedSignerKey out;
        if (!self)
            return out;
        const QString cleanDid = delegatorDid.trimmed();
        if (cleanDid.isEmpty())
            return out;
        if (const auto *signer = self->activeSigner(); signer && signer->isValid() && signer->signerDid() == cleanDid) {
            out.found = true;
            out.revoked = false;
            out.ed25519PubkeyB64 = signer->ed25519PubkeyB64();
            if (self->m_daemon && self->m_daemon->isRunning())
                out.mlDsa65PubPem = self->m_daemon->deviceIdentity().mlDsa65PublicKeyPem();
            else if (self->m_standaloneDaemon && *self->m_standaloneDaemon && (*self->m_standaloneDaemon)->isRunning())
                out.mlDsa65PubPem = (*self->m_standaloneDaemon)->deviceIdentity().mlDsa65PublicKeyPem();
            else if (self->m_localIdentity)
                out.mlDsa65PubPem = self->m_localIdentity->mlDsa65PublicKeyPem();
            return out;
        }
        if (const auto it = self->m_trustedDelegatorKeys.constFind(cleanDid); it != self->m_trustedDelegatorKeys.constEnd())
            return it.value();
        return out;
    };
}

void BezzController::configureDelegationVerifierOnMcpServer(OmarchyKit::AgentMesh::McpServer &server) {
    // Only the controller's loopback server needs a grant store installed.
    // RocksDaemon owns its server's budget and revocation database.
    if (&server == &m_mcp.rawServer())
        server.setRuntimeGrantStore(activeGrantStore());
    server.setDelegationKeyResolver(buildDelegationKeyResolver(), m_identity.appId);
}

void BezzController::setPrivacyLockDir(const QString &lockDir) {
    m_lockDir = lockDir.trimmed();
    if (m_vault && !m_lockDir.isEmpty())
        m_vault->setPrivacyLockDir(m_lockDir);
    refreshTrustState();
}

void BezzController::setAgentsDir(const QString &agentsDir) {
    m_agentsDir = agentsDir.trimmed();
    if (m_daemon && m_daemon->isRunning())
        (void)m_daemon->writeBezzAgentManifest();
    syncManifestAndCardSummary();
    emit trustStateChanged();
}

void BezzController::setRuntimeDir(const QString &runtimeDir) {
    m_runtimeDir = runtimeDir.trimmed();
}

OmarchyKit::AgentMesh::ActionGate *BezzController::activeActionGate() {
    if (m_daemon && m_daemon->isRunning())
        return &m_daemon->actionGate();
    return m_localActionGate.get();
}

OmarchyKit::AgentMesh::RuntimeGrantStore *BezzController::activeGrantStore() {
    if (m_daemon && m_daemon->isRunning())
        return &m_daemon->grantStore();
    if (m_standaloneDaemon) {
        auto *owner = m_standaloneDaemon->data();
        return owner && owner->isRunning() ? &owner->grantStore() : nullptr;
    }
    return m_localGrantStore.get();
}

const OmarchyKit::Crypto::ReceiptSigner *BezzController::activeSigner() const {
    if (m_daemon && m_daemon->isRunning())
        return &m_daemon->receiptSigner();
    if (m_standaloneDaemon) {
        auto *owner = m_standaloneDaemon->data();
        return owner && owner->isRunning() ? &owner->receiptSigner() : nullptr;
    }
    return m_localSigner.get();
}

void BezzController::registerToolsInto(OmarchyKit::AgentMesh::McpServer &server, OmarchyKit::AgentMesh::ActionGate *gate) {
    using namespace OmarchyKit::AgentMesh;
    static const QSet<QString> kReadOnly{
        QStringLiteral("bezz_get_state"),
        QStringLiteral("bezz_list_channels"),
        QStringLiteral("bezz_search_sources"),
        QStringLiteral("bezz_search_library"),
        QStringLiteral("bezz_get_playlist"),
        QStringLiteral("bezz_search_community_playlists"),
        QStringLiteral("bezz_monitor_community_feed"),
        QStringLiteral("bezz_list_cast_targets"),
        QStringLiteral("bezz_vault_list"),
        QStringLiteral("bezz_vault_transfers"),
        QStringLiteral("bezz_playlist_link_status"),
    };
    static const QSet<QString> kSensitiveRead{
        QStringLiteral("bezz_search_library"),
        QStringLiteral("bezz_vault_list"),
        QStringLiteral("bezz_vault_transfers"),
        QStringLiteral("bezz_playlist_link_status"),
    };
    static const QSet<QString> kOpenWorld{
        QStringLiteral("bezz_search_sources"),
        QStringLiteral("bezz_expand_playlist"),
        QStringLiteral("bezz_search_community_playlists"),
        QStringLiteral("bezz_import_community_playlist"),
        QStringLiteral("bezz_publish_playlist"),
        QStringLiteral("bezz_rate_community_playlist"),
        QStringLiteral("bezz_comment_community_playlist"),
        QStringLiteral("bezz_monitor_community_feed"),
        QStringLiteral("bezz_vault_send"),
        QStringLiteral("bezz_vault_pull"),
        QStringLiteral("bezz_playlist_link_create"),
        QStringLiteral("bezz_playlist_link_accept"),
        QStringLiteral("bezz_playlist_link_sync"),
        QStringLiteral("bezz_playlist_link_revoke"),
    };

    auto formatAsyncPayload = [](const QJsonObject &payload, bool isError) -> QJsonObject {
        return QJsonObject{
            {QStringLiteral("content"),
             QJsonArray{QJsonObject{
                 {QStringLiteral("type"), QStringLiteral("text")},
                 {QStringLiteral("text"), QString::fromUtf8(QJsonDocument(payload).toJson(QJsonDocument::Compact))},
             }}},
            {QStringLiteral("isError"), isError},
        };
    };

    QPointer<BezzController> self(this);
    QPointer<McpServer> serverGuard(&server);
    if (m_daemon && m_daemon->isRunning() && &m_daemon->mcpServer() == &server) {
        configureDelegationVerifierOnMcpServer(server);
    } else if (!m_startServer) {
        // In --daemon the server already owns its resolver and grant store.
        // Use that same authority for mesh intents handled by this controller.
        auto *owner = qobject_cast<omarchy::daemon::RocksDaemon *>(server.parent());
        if (owner && owner->isRunning() && &owner->mcpServer() == &server && &owner->actionGate() == gate)
            m_standaloneDaemon.emplace(owner);
    }
    const QJsonArray specs = mcpToolSpecs();
    for (const QJsonValue &val : specs) {
        const QJsonObject obj = val.toObject();
        const QString name = obj.value(QStringLiteral("name")).toString().trimmed();
        if (name.isEmpty())
            continue;

        McpToolSpec spec;
        spec.name = name;
        spec.description = obj.value(QStringLiteral("description")).toString();
        spec.inputSchema = obj.value(QStringLiteral("inputSchema")).toObject();
        spec.readOnlyHint = kReadOnly.contains(name);
        spec.sensitiveReadHint = kSensitiveRead.contains(name);
        spec.openWorldHint = kOpenWorld.contains(name);
        spec.destructiveHint = (name == QLatin1String("bezz_remove_channel")
                                || name == QLatin1String("bezz_merge_playlists")
                                || name == QLatin1String("bezz_playlist_link_revoke"));
        if (name == QLatin1String("bezz_remove_channel")
            || name == QLatin1String("bezz_playlist_link_revoke")
            || name == QLatin1String("bezz_publish_playlist")) {
            spec.gateTier = GateTier::ExceptionGate;
        } else if (name == QLatin1String("bezz_vault_send")
                   || name == QLatin1String("bezz_vault_pull")
                   || name == QLatin1String("bezz_playlist_link_create")
                   || name == QLatin1String("bezz_playlist_link_accept")
                   || name == QLatin1String("bezz_playlist_link_sync")) {
            spec.gateTier = GateTier::SessionBatchGrant;
        } else {
            spec.gateTier = GateTier::AutoAllow;
        }

        // `bezz_create_smart_channel` is synchronous and uses McpToolOutcome::Kind::InputRequired
        // for MRTR form elicitation when title is omitted.
        if (name == QLatin1String("bezz_create_smart_channel")) {
            server.registerTool(spec, [self](const QString &toolName, const QJsonObject &args, const McpRequestContext &ctx) -> McpToolOutcome {
                if (!self) {
                    return McpServer::makeCompleted({{QStringLiteral("ok"), false}, {QStringLiteral("error"), QStringLiteral("controller_destroyed")}}, true);
                }
                QJsonObject effectiveArgs = args;
                if (args.value(QStringLiteral("title")).toString().trimmed().isEmpty()
                    && !args.value(QStringLiteral("items")).toArray().isEmpty()) {
                    QString acceptedTitle;
                    for (const McpInputResponse &resp : ctx.inputResponses) {
                        if (resp.action == QLatin1String("accept")) {
                            acceptedTitle = resp.content.value(QStringLiteral("title")).toString().trimmed();
                            if (!acceptedTitle.isEmpty())
                                break;
                        } else if (resp.action == QLatin1String("decline") || resp.action == QLatin1String("cancel")) {
                            return McpServer::makeCompleted({
                                {QStringLiteral("ok"), false},
                                {QStringLiteral("error"), QStringLiteral("operator_declined_elicitation")},
                            }, true);
                        }
                    }
                    if (acceptedTitle.isEmpty()) {
                        const QJsonObject schema{
                            {QStringLiteral("type"), QStringLiteral("object")},
                            {QStringLiteral("properties"),
                             QJsonObject{
                                 {QStringLiteral("title"),
                                  QJsonObject{
                                      {QStringLiteral("type"), QStringLiteral("string")},
                                      {QStringLiteral("title"), QStringLiteral("Channel Title")},
                                      {QStringLiteral("description"), QStringLiteral("Name for the new Smart Channel")},
                                  }},
                             }},
                            {QStringLiteral("required"), QJsonArray{QStringLiteral("title")}},
                        };
                        McpToolOutcome el = McpServer::makeFormElicitation(
                            QStringLiteral("Provide a title for this Smart Channel"), schema);
                        if (!self->m_daemon || !self->m_daemon->isRunning()) {
                            self->m_pendingElicitation = el.elicitation.toJson().toVariantMap();
                            emit self->pendingElicitationChanged();
                        }
                        return el;
                    }
                    effectiveArgs.insert(QStringLiteral("title"), acceptedTitle);
                }

                const QJsonObject res = self->invokeMcpTool(toolName, effectiveArgs);
                return McpServer::makeCompleted(res, !res.value(QStringLiteral("ok")).toBool(true));
            });
            continue;
        }

        // All other Bezz tools execute via OmarchyKit::AgentMesh::McpServer::registerAsyncTool
        // so deferred/async network and discovery tools resolve via continuations (zero nested QEventLoop::exec()).
        server.registerAsyncTool(
            spec,
            [self, serverGuard, gate, toolName = name, formatAsyncPayload](
                const QJsonObject &args,
                const McpRequestContext &ctx,
                std::stop_token stopToken,
                std::function<void(const QJsonObject &result)> complete
            ) {
                if (stopToken.stop_requested() || !serverGuard)
                    return;
                if (!self) {
                    complete(formatAsyncPayload({{QStringLiteral("ok"), false}, {QStringLiteral("error"), QStringLiteral("controller_destroyed")}}, true));
                    return;
                }
                // Note: `bezz_remove_channel`, `bezz_vault_send`, and `bezz_vault_pull` are already
                // enforced once by McpServer::evaluateToolGate via `spec.gateTier == GateTier::ExceptionGate`.
                // Only `bezz_merge_playlists` with `removeSource=true` needs conditional checking here.
                const bool requiresExceptionGate =
                    (toolName == QLatin1String("bezz_merge_playlists") && args.value(QStringLiteral("removeSource")).toBool(false));
                if (requiresExceptionGate) {
                    if (!gate) {
                        complete(formatAsyncPayload({
                            {QStringLiteral("ok"), false},
                            {QStringLiteral("error"), QStringLiteral("exception_gate_unavailable")},
                            {QStringLiteral("a2a_task_state"), QStringLiteral("TASK_STATE_AUTH_REQUIRED")},
                        }, true));
                        return;
                    }
                    const GateVerdict spoof = McpLoopbackServer::checkExceptionGateWithMetaChallenge(
                        *gate, toolName, args, ctx.provenance, /*destructive=*/true);
                    if (!spoof.allowed) {
                        GateChallengeRequest chReq;
                        chReq.tier = GateTier::ExceptionGate;
                        chReq.actionKind = toolName;
                        chReq.riskClass = QStringLiteral("destructive");
                        chReq.contextId = QStringLiteral("personal");
                        chReq.scope = QStringLiteral("mcp.tool:") + toolName;
                        chReq.summary = QStringLiteral("Trusted UI approval required for destructive merge");
                        chReq.payload = args;
                        chReq.originApp = self->m_identity.appId;
                        chReq.targetApp = self->m_identity.appId;
                        const GateChallenge ch = gate->createChallenge(chReq);
                        self->queueExceptionGateFromActionGate(ch.challengeId, toolName, args);
                        complete(formatAsyncPayload({
                            {QStringLiteral("ok"), false},
                            {QStringLiteral("error"), QStringLiteral("exception_gate_required")},
                            {QStringLiteral("challenge_id"), ch.challengeId},
                            {QStringLiteral("a2a_task_state"), QStringLiteral("TASK_STATE_AUTH_REQUIRED")},
                        }, true));
                        return;
                    }
                }

                struct AsyncCallState {
                    std::atomic<bool> settled{false};
                    std::function<void(const QJsonObject &)> complete;
                };
                auto state = std::make_shared<AsyncCallState>();
                state->complete = std::move(complete);
                QPointer<QTimer> timeoutTimer = new QTimer(serverGuard.data());
                timeoutTimer->setSingleShot(true);
                QObject::connect(timeoutTimer, &QTimer::timeout, serverGuard.data(), [state, serverGuard, stopToken, timeoutTimer, formatAsyncPayload]() {
                    if (timeoutTimer)
                        timeoutTimer->deleteLater();
                    if (state->settled.exchange(true, std::memory_order_acq_rel))
                        return;
                    if (!serverGuard || stopToken.stop_requested())
                        return;
                    if (state->complete) {
                        state->complete(formatAsyncPayload(
                            {{QStringLiteral("ok"), false}, {QStringLiteral("error"), QStringLiteral("tool_timeout")}},
                            true));
                    }
                });
                timeoutTimer->start(15000);

                // The gate has authorized this call. Latch before any external
                // work can yield to another request on the same principal.
                if (ctx.taintLatch && (toolName == QLatin1String("bezz_vault_pull")
                    || toolName == QLatin1String("bezz_playlist_link_accept")
                    || toolName == QLatin1String("bezz_playlist_link_sync"))) {
                    ctx.taintLatch->observe(ContextTaintLevel::EphemeralRemote, toolName,
                                            QStringLiteral("external:mcp-batch-sync"));
                }
                self->invokeMcpToolAsync(
                    toolName,
                    args,
                    [state, serverGuard, stopToken, timeoutTimer, formatAsyncPayload](const QJsonObject &res) {
                        if (timeoutTimer) {
                            timeoutTimer->stop();
                            timeoutTimer->deleteLater();
                        }
                        if (state->settled.exchange(true, std::memory_order_acq_rel))
                            return;
                        if (!serverGuard || stopToken.stop_requested())
                            return;
                        if (state->complete) {
                            state->complete(formatAsyncPayload(res, !res.value(QStringLiteral("ok")).toBool(true)));
                        }
                    });
            });
    }
}

OmarchyKit::AgentMesh::AcpServer::PromptHandler BezzController::createAcpPromptHandler() {
    QPointer<BezzController> self(this);
    return [self](
               const OmarchyKit::AgentMesh::AcpSessionState &session,
               const QJsonArray &promptBlocks,
               const OmarchyKit::AgentMesh::AcpServer::ChunkEmitter &emitChunk,
               const OmarchyKit::AgentMesh::AcpServer::PermissionRequester &requestPermission,
               std::function<void(bool ok, const QString &stopReasonOrError)> finish) {
        if (!self || !self->m_backend) {
            finish(false, QStringLiteral("controller_unavailable"));
            return;
        }
        QString promptText;
        for (const QJsonValue &v : promptBlocks) {
            const QJsonObject obj = v.toObject();
            if (obj.value(QStringLiteral("type")).toString() == QLatin1String("text"))
                promptText += obj.value(QStringLiteral("text")).toString();
        }
        const QString clean = promptText.trimmed();
        if (clean.startsWith(QLatin1Char('{'))) {
            QJsonParseError perr {};
            const QJsonDocument pdoc = QJsonDocument::fromJson(clean.toUtf8(), &perr);
            if (perr.error == QJsonParseError::NoError && pdoc.isObject()) {
                const QJsonObject intent = pdoc.object();
                if (intent.value(QStringLiteral("schema")).toString() == QLatin1String("omarchy.a2a-vault-intent/v1")) {
                    const QString act = intent.value(QStringLiteral("action")).toString().trimmed();
                    const bool isReadOnlyIntent = (act == QLatin1String("vault.list")
                                                   || act == QLatin1String("playlist.link.status"));
                    if (!isReadOnlyIntent
                        && (session.mode == QLatin1String("observe") || !self->allowSafeWrite())) {
                        const QJsonObject denied{
                            {QStringLiteral("ok"), false},
                            {QStringLiteral("action"), act},
                            {QStringLiteral("error"), QStringLiteral("authority_refused_observe_or_wheel_held")},
                        };
                        emitChunk(QString::fromUtf8(QJsonDocument(denied).toJson(QJsonDocument::Compact)));
                        finish(true, QStringLiteral("end_turn"));
                        return;
                    }
                    const QJsonObject res = self->handleA2aVaultIntent(intent, /*fromRemoteMesh=*/false);
                    emitChunk(QString::fromUtf8(QJsonDocument(res).toJson(QJsonDocument::Compact)));
                    finish(true, QStringLiteral("end_turn"));
                    return;
                }
            }
        }
        if (clean.contains(QLatin1String("[request_permission]"))) {
            const QJsonObject toolCall{
                {QStringLiteral("toolCallId"), QStringLiteral("acp_tc_perm_1")},
                {QStringLiteral("name"), QStringLiteral("bezz_create_smart_channel")},
                {QStringLiteral("title"), QStringLiteral("Curate playlist via ACP")},
                {QStringLiteral("kind"), QStringLiteral("other")},
            };
            const QJsonArray options{
                QJsonObject{{QStringLiteral("optionId"), QStringLiteral("allow_once")},
                            {QStringLiteral("kind"), QStringLiteral("allow_once")},
                            {QStringLiteral("name"), QStringLiteral("Allow once")}},
                QJsonObject{{QStringLiteral("optionId"), QStringLiteral("reject_once")},
                            {QStringLiteral("kind"), QStringLiteral("reject_once")},
                            {QStringLiteral("name"), QStringLiteral("Reject")}},
            };
            requestPermission(toolCall, options, [emitChunk, finish, session](bool granted, const QString &optionId) {
                emitChunk(QStringLiteral("ACP permission %1 (%2) in mode %3.")
                              .arg(granted ? QStringLiteral("granted") : QStringLiteral("denied"),
                                   optionId.isEmpty() ? QStringLiteral("none") : optionId,
                                   session.mode));
                finish(true, QStringLiteral("end_turn"));
            });
            return;
        }

        const QJsonObject state = self->invokeMcpTool(QStringLiteral("bezz_get_state"), {});
        const QString activeTitle = state.value(QStringLiteral("currentTitle")).toString();
        const int total = state.value(QStringLiteral("totalChannels")).toInt();
        emitChunk(QStringLiteral("Bezz ACP (%1, model %2): %3 channels ready%4. Prompt: %5")
                      .arg(session.mode,
                           session.modelId)
                      .arg(total)
                      .arg(activeTitle.isEmpty() ? QString() : (QStringLiteral(", tuned to ") + activeTitle),
                           clean.left(120)));
        finish(true, QStringLiteral("end_turn"));
    };
}

QJsonObject BezzController::executeDeferredGateTool(const QString &toolName, const QJsonObject &args) {
    if (!m_backend)
        return {{QStringLiteral("ok"), false}, {QStringLiteral("error"), QStringLiteral("backend_unavailable")}};

    if (toolName == QLatin1String("bezz_remove_channel")) {
        const QString id = args.value(QStringLiteral("channelId")).toString().trimmed();
        const bool removed = m_backend->removeSmartChannel(id);
        if (removed) {
            m_agentActedRecently = true;
            m_backend->showToast(tr("Removed playlist via Security Gate"), QStringLiteral("success"));
        }
        return {{QStringLiteral("ok"), removed}, {QStringLiteral("channelId"), id}};
    }
    if (toolName == QLatin1String("bezz_merge_playlists")) {
        const QString srcId = args.value(QStringLiteral("sourceChannelId")).toString().trimmed();
        const QString dstId = args.value(QStringLiteral("targetChannelId")).toString().trimmed();
        const bool removeSrc = args.value(QStringLiteral("removeSource")).toBool(false);
        const bool ok = m_backend->mergePlaylists(srcId, dstId, removeSrc);
        if (ok) {
            m_agentActedRecently = true;
            if (removeSrc)
                m_backend->showToast(tr("Merged & removed source via Security Gate"), QStringLiteral("success"));
        }
        return {{QStringLiteral("ok"), ok}, {QStringLiteral("sourceChannelId"), srcId}, {QStringLiteral("targetChannelId"), dstId}};
    }
    if (toolName == QLatin1String("bezz_vault_send")
        || toolName == QLatin1String("bezz_vault_pull")
        || toolName == QLatin1String("bezz_playlist_link_create")
        || toolName == QLatin1String("bezz_playlist_link_accept")
        || toolName == QLatin1String("bezz_playlist_link_sync")
        || toolName == QLatin1String("bezz_playlist_link_revoke")) {
        return invokeMcpTool(toolName, args);
    }
    return {{QStringLiteral("ok"), false}, {QStringLiteral("error"), QStringLiteral("unsupported_gate_tool")}};
}

void BezzController::initTrustAndDaemonSubsystem() {
    m_daemonExternal = false;
    m_daemonRunning = false;

    if (m_startServer) {
        omarchy::daemon::RocksDaemonOptions opts;
        opts.runtimeDir = m_runtimeDir;
        opts.stateDir = m_stateDir;
        opts.dataDir = m_dataDir;
        opts.configDir = m_backend ? m_backend->configDir() : OmarchyKit::Core::FsUtil::xdgConfigDir(m_identity.configFolder);
        opts.agentsDir = m_agentsDir;
        opts.identityDir = m_dataDir + QStringLiteral("/identity");
        opts.meshSocketPath = m_meshSocketPath;
        opts.lockDir = m_lockDir;
        opts.startLoopbackHttp = (m_mockHost || m_consent.isGranted());

        auto daemon = std::make_unique<omarchy::daemon::RocksDaemon>();
        QString startErr;
        if (daemon->start(opts, &startErr)) {
            m_daemon = std::move(daemon);
            registerToolsInto(m_daemon->mcpServer(), &m_daemon->actionGate());
            m_daemon->setAcpPromptHandler(createAcpPromptHandler());
            m_daemon->setDeferredToolExecutor([this](const QString &t, const QJsonObject &a) {
                return executeDeferredGateTool(t, a);
            });
            m_mcp.setStore(&m_daemon->store());
            m_mcp.setActionGate(&m_daemon->actionGate());
            configureDelegationVerifierOnMcpServer(m_mcp.rawServer());

            m_daemonRunning = true;
            m_acpSocketPath = m_daemon->acpSocketPath();
            m_mcpSocketPath = m_daemon->mcpSocketPath();
            m_controlSocketPath = m_daemon->controlSocketPath();
            m_agentsManifestPath = m_daemon->agentsManifestPath();
            m_daemonStatusText = tr("Embedded daemon active · AF_UNIX");

            connect(m_daemon.get(), &omarchy::daemon::RocksDaemon::pendingExceptionGatesChanged, this, [this] {
                OmarchyKit::Core::PeerProvenance selfPeer = selfTrustedUiProvenance();
                selfPeer.verified = true;
                const auto pub = m_daemon->dispatchControlRpc(
                    QStringLiteral("gate.list"),
                    QJsonObject{},
                    1,
                    selfPeer);
                const QJsonArray arr = pub.value(QStringLiteral("result")).toObject().value(QStringLiteral("challenges")).toArray();
                if (!arr.isEmpty()) {
                    const QJsonObject first = arr.first().toObject();
                    const QString cid = first.value(QStringLiteral("challenge_id")).toString();
                    if (m_pendingExceptionGate.value(QStringLiteral("challengeId")).toString() != cid) {
                        queueExceptionGateFromActionGate(
                            cid,
                            first.value(QStringLiteral("tool_name")).toString(),
                            {});
                    }
                } else if (!m_pendingExceptionGate.isEmpty()
                           && !m_pendingExceptionGate.value(QStringLiteral("routedViaMesh")).toBool()) {
                    m_pendingExceptionGate.clear();
                    emit pendingExceptionGateChanged();
                }
            });
            connect(m_daemon.get(), &omarchy::daemon::RocksDaemon::pendingElicitationsChanged, this, [this] {
                OmarchyKit::Core::PeerProvenance selfPeer = selfTrustedUiProvenance();
                selfPeer.verified = true;
                const auto res = m_daemon->dispatchControlRpc(
                    QStringLiteral("elicitation.list"),
                    QJsonObject{},
                    1,
                    selfPeer);
                const QJsonArray arr = res.value(QStringLiteral("result")).toObject().value(QStringLiteral("elicitations")).toArray();
                m_pendingElicitation = arr.isEmpty() ? QVariantMap{} : arr.first().toObject().toVariantMap();
                emit pendingElicitationChanged();
            });
            refreshTrustState();
            return;
        }

        if (startErr == QLatin1String("daemon_already_running")) {
            m_acpSocketPath = m_runtimeDir + QStringLiteral("/acp.sock");
            m_mcpSocketPath = m_runtimeDir + QStringLiteral("/mcp.sock");
            m_controlSocketPath = m_runtimeDir + QStringLiteral("/control.sock");
            const QJsonObject health = OmarchyKit::Core::UnixJsonRpcClient::call(
                m_controlSocketPath, QStringLiteral("health.v2"), QJsonObject{}, 500);
            const QJsonObject hRes = health.value(QStringLiteral("result")).toObject();
            if (!hRes.isEmpty()) {
                m_daemonRunning = true;
                m_daemonExternal = true;
                m_externalLoopbackRunning = hRes.value(QStringLiteral("loopback_tcp_enabled")).toBool(false);
                m_externalLoopbackOrigin = hRes.value(QStringLiteral("loopback_origin")).toString();
                m_daemonStatusText = tr("Single-owner daemon · AF_UNIX");
            }
        }
    }

    // In-process fallback trust stores (when startServer == false in UI/tests, or external daemon attached).
    OmarchyKit::AgentMesh::SqliteStoreOpenOptions dbOpts;
    dbOpts.dbPath = m_stateDir + QStringLiteral("/trust.db");
    dbOpts.contextId = QStringLiteral("personal");
    dbOpts.privacyTier = OmarchyKit::Core::PrivacyTier::Standard;
    dbOpts.hlcNodeId = QStringLiteral("omarchy-rocks-ui");
    if (dbOpts.dbPath.trimmed() != QLatin1String(":memory:")) {
        QString keyErr;
        const QString provisioned = OmarchyKit::AgentMesh::SqliteStore::loadOrProvisionKeyHex(
            dbOpts.dbPath,
            QStringLiteral("omarchy-rocks-trust-db-key"),
            QStringLiteral("OMARCHY_ROCKS_TRUST_DB_KEY"),
            &keyErr);
        if (provisioned.isEmpty()) {
            qWarning("BezzController: failed to provision SQLCipher key for trust.db: %s",
                     qPrintable(keyErr));
        } else {
            dbOpts.encryptionKeyHex = provisioned;
        }
    }
    if (!dbOpts.encryptionKeyHex.isEmpty() || dbOpts.dbPath.trimmed() == QLatin1String(":memory:")) {
        const auto trustOpenRes = m_localStore.open(dbOpts);
        if (!trustOpenRes.ok) {
            qWarning("BezzController: failed to open encrypted trust.db: %s",
                     qPrintable(trustOpenRes.message));
        }
    }
    if (!dbOpts.encryptionKeyHex.isEmpty()) {
        OPENSSL_cleanse(
            dbOpts.encryptionKeyHex.data(),
            static_cast<size_t>(dbOpts.encryptionKeyHex.size()) * sizeof(QChar));
        dbOpts.encryptionKeyHex.clear();
    }

    m_localIdentity = std::make_unique<OmarchyKit::Crypto::DeviceIdentity>(m_dataDir + QStringLiteral("/identity"), true);
    const QString did = m_localIdentity->isValid()
                            ? (QStringLiteral("did:omarchy:rocks:") + m_localIdentity->ed25519FingerprintSha256().left(16))
                            : QStringLiteral("did:omarchy:rocks:ephemeral");
    m_localSigner = std::make_unique<OmarchyKit::Crypto::ReceiptSigner>(
        m_localIdentity->isValid()
            ? m_localIdentity->makeReceiptSigner(did, QStringLiteral("omarchy:rocks"))
            : OmarchyKit::Crypto::ReceiptSigner::generateEphemeral(did));
    m_localGrantStore = std::make_unique<OmarchyKit::AgentMesh::RuntimeGrantStore>(&m_localStore);
    m_localActionGate = std::make_unique<OmarchyKit::AgentMesh::ActionGate>(&m_localStore, m_localSigner.get());
    m_mcp.setStore(&m_localStore);
    m_mcp.setActionGate(m_localActionGate.get());
    configureDelegationVerifierOnMcpServer(m_mcp.rawServer());

    if (!m_daemonRunning)
        m_daemonStatusText = tr("Standby · Local trust store");

    syncManifestAndCardSummary();
    refreshTrustState();
}

void BezzController::syncManifestAndCardSummary() {
    using namespace OmarchyKit::AgentMesh;
    using namespace OmarchyKit::Crypto;

    const auto *signer = activeSigner();
    const QString acpSock = m_acpSocketPath.isEmpty() ? (m_runtimeDir + QStringLiteral("/acp.sock")) : m_acpSocketPath;
    if (!m_agentsDir.isEmpty()) {
        if (!m_daemon || !m_daemon->isRunning()) {
            AcpAgentManifest m;
            m.schema = QString::fromLatin1(kAcpAgentManifestSchemaV1);
            m.agentId = QStringLiteral("bezz");
            m.name = QStringLiteral("Bezz — Omarchy Rocks Curator");
            m.description = QStringLiteral("Native Omarchy Rocks AI VJ, media curator & crate manager over AF_UNIX ACP/MCP");
            m.version = m_identity.version;
            m.transport = QStringLiteral("unix");
            m.socketPath = acpSock;
            m.url = QStringLiteral("unix://") + acpSock;
            if (signer && signer->isValid())
                m.did = signer->signerDid();
            m.capabilities = {QStringLiteral("acp.v1"), QStringLiteral("mcp.2025-11-25"), QStringLiteral("mcp.2026-07-28"),
                              QStringLiteral("media.curation"), QStringLiteral("playlist.studio"), QStringLiteral("privacy.redaction")};
            for (const QJsonValue &v : mcpToolSpecs()) {
                const QJsonObject t = v.toObject();
                m.skills.append(QJsonObject{
                    {QStringLiteral("id"), t.value(QStringLiteral("name")).toString()},
                    {QStringLiteral("name"), t.value(QStringLiteral("name")).toString()},
                    {QStringLiteral("description"), t.value(QStringLiteral("description")).toString()},
                });
            }
            m_agentsManifestPath = QDir(m_agentsDir).filePath(QStringLiteral("bezz.json"));
            (void)OmarchyKit::Core::FsUtil::writeAtomicFile(
                m_agentsManifestPath, QJsonDocument(m.toManifestJson()).toJson(QJsonDocument::Indented), false);
        }
    }

    QJsonObject card;
    QString pinnedEd;
    QByteArray pinnedMlDsa;
    if (m_daemonExternal && !m_controlSocketPath.isEmpty()) {
        const QJsonObject resp = OmarchyKit::Core::UnixJsonRpcClient::call(m_controlSocketPath, QStringLiteral("agents.card"), QJsonObject{}, 400);
        card = resp.value(QStringLiteral("result")).toObject();
        if (m_localSigner && m_localSigner->isValid())
            pinnedEd = m_localSigner->ed25519PubkeyB64();
        if (m_localIdentity)
            pinnedMlDsa = m_localIdentity->mlDsa65PublicKeyPem();
    } else if (m_daemon && m_daemon->isRunning()) {
        card = m_daemon->signedAgentCard();
        pinnedEd = m_daemon->receiptSigner().ed25519PubkeyB64();
        pinnedMlDsa = m_daemon->deviceIdentity().mlDsa65PublicKeyPem();
    } else if (signer && signer->isValid()) {
        card = AgentsDirProjection::projectCombinedWellKnownCard(
            m_agentsDir, *signer, QStringLiteral("Omarchy Rocks — Bezz"), QStringLiteral("unix://") + acpSock);
        pinnedEd = signer->ed25519PubkeyB64();
        if (m_localIdentity)
            pinnedMlDsa = m_localIdentity->mlDsa65PublicKeyPem();
    }

    const bool sigOk = !card.isEmpty() && !pinnedEd.isEmpty()
                       && verifyAgentCard(card, pinnedEd, pinnedMlDsa);
    const QVector<AcpAgentManifest> manifests = AgentsDirProjection::loadAgentsDir(m_agentsDir);
    bool bezzLoaded = false;
    for (const auto &man : manifests) {
        if (man.agentId == QLatin1String("bezz"))
            bezzLoaded = true;
    }

    m_agentCardSummary = QVariantMap{
        {QStringLiteral("manifestExists"), bezzLoaded && QFileInfo::exists(m_agentsManifestPath)},
        {QStringLiteral("manifestPath"), m_agentsManifestPath},
        {QStringLiteral("signatureVerified"), sigOk},
        {QStringLiteral("signerDid"), signer ? signer->signerDid() : QString()},
        {QStringLiteral("pqcSigned"), (signer && signer->hasPqcCosigner()) || !pinnedMlDsa.isEmpty()},
        {QStringLiteral("fingerprint"), m_daemon && m_daemon->isRunning()
                                            ? m_daemon->deviceIdentity().ed25519FingerprintSha256().left(16)
                                            : (m_localIdentity ? m_localIdentity->ed25519FingerprintSha256().left(16) : QString())},
        {QStringLiteral("skillsCount"), static_cast<int>(card.value(QStringLiteral("skills")).toArray().size())},
    };
}

void BezzController::refreshTrustState() {
    using namespace OmarchyKit::AgentMesh;

    if (m_daemonExternal && !m_controlSocketPath.isEmpty()) {
        const QJsonObject health = OmarchyKit::Core::UnixJsonRpcClient::call(m_controlSocketPath, QStringLiteral("health.v2"), QJsonObject{}, 300);
        const QJsonObject hRes = health.value(QStringLiteral("result")).toObject();
        const bool alive = !hRes.isEmpty();
        m_daemonRunning = alive;
        m_externalLoopbackRunning = alive && hRes.value(QStringLiteral("loopback_tcp_enabled")).toBool(false);
        m_externalLoopbackOrigin = alive ? hRes.value(QStringLiteral("loopback_origin")).toString() : QString();
        m_daemonStatusText = alive ? tr("Single-owner daemon · AF_UNIX") : tr("Daemon disconnected");

        if (alive) {
            const QJsonObject gList = OmarchyKit::Core::UnixJsonRpcClient::call(
                m_controlSocketPath, QStringLiteral("gate.list"), QJsonObject{}, 300);
            // A redacted list describes work held by the daemon. Without a
            // nonce this viewer cannot answer and must not open a modal.
            QJsonArray chArr;
            const auto challenges = gList.value(QStringLiteral("result")).toObject().value(QStringLiteral("challenges")).toArray();
            for (const auto &entry : challenges) {
                const auto challenge = entry.toObject();
                if (!challenge.value(QStringLiteral("challenge_id")).toString().trimmed().isEmpty()
                    && !challenge.value(QStringLiteral("nonce")).toString().trimmed().isEmpty())
                    chArr.append(challenge);
            }
            if (m_pendingExceptionGateBusy || m_pendingExceptionGate.value(QStringLiteral("routedViaMesh")).toBool()) {
                // The external daemon cannot retire a pending mesh decision.
            } else if (chArr.isEmpty()) {
                if (!m_pendingExceptionGate.isEmpty()) {
                    m_pendingExceptionGate.clear();
                    emit pendingExceptionGateChanged();
                }
            } else {
                const QJsonObject first = chArr.first().toObject();
                const QString nextCid = first.value(QStringLiteral("challenge_id")).toString();
                if (m_pendingExceptionGate.value(QStringLiteral("challengeId")).toString() != nextCid) {
                    const QString tName = first.value(QStringLiteral("tool_name")).toString();
                    const QString gateTier = first.value(QStringLiteral("tier")).toString(QStringLiteral("exception_gate"));
                    const bool isBatch = (gateTier == QLatin1String("session_batch_grant"));
                    const qint64 createdMs = first.value(QStringLiteral("created_at_ms")).toInteger(0);
                    const qint64 expiresMs = first.value(QStringLiteral("expires_at_ms")).toInteger(0);
                    const int ttlSec = (expiresMs > createdMs && createdMs > 0)
                                           ? static_cast<int>((expiresMs - createdMs) / 1000)
                                           : 0;
                    const QString actionLabel = tName.isEmpty() ? first.value(QStringLiteral("action_kind")).toString() : tName;
                    m_pendingExceptionGate = QVariantMap{
                        {QStringLiteral("challengeId"), nextCid},
                        {QStringLiteral("nonce"), first.value(QStringLiteral("nonce")).toString()},
                        {QStringLiteral("gateTier"), gateTier},
                        {QStringLiteral("originApp"), first.value(QStringLiteral("origin_app")).toString(m_identity.appId)},
                        {QStringLiteral("targetApp"), first.value(QStringLiteral("target_app")).toString(m_identity.appId)},
                        {QStringLiteral("maxOps"), first.value(QStringLiteral("max_ops")).toInt(isBatch ? 1 : 0)},
                        {QStringLiteral("ttlSec"), ttlSec},
                        {QStringLiteral("title"), isBatch ? tr("Approve Session Batch Grant?") : tr("Approve Destructive Action?")},
                        {QStringLiteral("reason"), isBatch
                                                       ? tr("Explicit operator approval is required for batch action \"%1\".").arg(actionLabel)
                                                       : tr("Explicit operator approval is required for destructive action \"%1\".").arg(actionLabel)},
                        {QStringLiteral("toolName"), tName},
                        {QStringLiteral("riskClass"), first.value(QStringLiteral("risk_class")).toString()},
                        {QStringLiteral("contextId"), first.value(QStringLiteral("context_id")).toString()},
                        {QStringLiteral("scope"), first.value(QStringLiteral("scope")).toString()},
                        {QStringLiteral("digestShort"), first.value(QStringLiteral("proposal_digest")).toString().left(12)},
                        {QStringLiteral("error"), QString()},
                    };
                    emit pendingExceptionGateChanged();
                }
            }

            const QJsonObject eList = OmarchyKit::Core::UnixJsonRpcClient::call(
                m_controlSocketPath, QStringLiteral("elicitation.list"), QJsonObject{}, 300);
            const QJsonArray eArr = eList.value(QStringLiteral("result")).toObject().value(QStringLiteral("elicitations")).toArray();
            const QVariantMap nextElic = eArr.isEmpty() ? QVariantMap{} : eArr.first().toObject().toVariantMap();
            if (nextElic.value(QStringLiteral("elicitationId")) != m_pendingElicitation.value(QStringLiteral("elicitationId"))) {
                m_pendingElicitation = nextElic;
                emit pendingElicitationChanged();
            }
        }
    }

    // Check PrivacyShieldLock dir and optional $OMARCHY_MESH_SOCK
    const LockDirInspection lockState = m_lockDir.isEmpty()
                                            ? LockDirInspection{}
                                            : PrivacyShieldLock::inspectLockDir(m_lockDir, false);
    QJsonObject meshPrivacy;
    bool nextMeshConnected = false;
    if (!m_meshSocketPath.isEmpty() && QFileInfo::exists(m_meshSocketPath)) {
        QString err;
        MeshClient client(m_meshSocketPath);
        const QJsonObject rpcResp = client.privacyStatus({}, 250, &err);
        if (err.isEmpty() && !rpcResp.isEmpty() && !rpcResp.contains(QStringLiteral("error"))) {
            meshPrivacy = rpcResp.contains(QStringLiteral("result")) && rpcResp.value(QStringLiteral("result")).isObject()
                              ? rpcResp.value(QStringLiteral("result")).toObject()
                              : rpcResp;
            nextMeshConnected = true;
        }
    }

    auto tierRank = [](const QString &t) -> int {
        const QString norm = t.trimmed().toLower();
        if (norm == QLatin1String("existence_hidden"))
            return 3;
        switch (OmarchyKit::Core::parsePrivacyTier(norm)) {
        case OmarchyKit::Core::PrivacyTier::LocalOnly:
            return 2;
        case OmarchyKit::Core::PrivacyTier::Confidential:
            return 1;
        case OmarchyKit::Core::PrivacyTier::Standard:
            return 0;
        }
        return 0;
    };
    auto canonicalTierName = [](const QString &t) -> QString {
        const QString norm = t.trimmed().toLower();
        if (norm == QLatin1String("existence_hidden"))
            return QStringLiteral("existence_hidden");
        return OmarchyKit::Core::privacyTierToString(OmarchyKit::Core::parsePrivacyTier(norm));
    };

    const QString rawMeshTier = meshPrivacy.value(QStringLiteral("effective_tier")).toString().trimmed().toLower();
    const bool meshExistenceHidden = meshPrivacy.value(QStringLiteral("existence_hidden")).toBool(false)
                                     || rawMeshTier == QLatin1String("existence_hidden");
    const QString meshTier = meshExistenceHidden ? QStringLiteral("existence_hidden") : rawMeshTier;
    const bool meshShield = meshPrivacy.value(QStringLiteral("shield_active")).toBool(false)
                            || meshExistenceHidden
                            || OmarchyKit::Core::parsePrivacyTier(meshTier) == OmarchyKit::Core::PrivacyTier::LocalOnly;

    QString lockTier;
    if (lockState.shieldActive) {
        for (const ActiveShieldLockInfo &lk : lockState.activeLocks) {
            if (lockTier.isEmpty() || tierRank(lk.tier) > tierRank(lockTier))
                lockTier = lk.tier.trimmed().toLower();
        }
    }
    const bool nextShieldActive = lockState.shieldActive || meshShield;
    QString nextTier = QStringLiteral("standard");
    if (tierRank(lockTier) >= tierRank(meshTier) && !lockTier.isEmpty())
        nextTier = canonicalTierName(lockTier);
    else if (!meshTier.isEmpty())
        nextTier = canonicalTierName(meshTier);
    else if (!lockTier.isEmpty())
        nextTier = canonicalTierName(lockTier);
    const QString nextReason = nextShieldActive
                                   ? (lockState.shieldActive ? lockState.reason : QStringLiteral("mesh_shield_active"))
                                   : QStringLiteral("clear");

    const bool shieldChanged = (nextShieldActive != m_privacyShieldActive)
                               || (nextTier != m_privacyEffectiveTier)
                               || (nextReason != m_privacyShieldReason);
    m_meshConnected = nextMeshConnected;
    m_privacyShieldActive = nextShieldActive;
    m_privacyEffectiveTier = nextTier;
    m_privacyShieldReason = nextReason;

    // Reload active rg_ grants (exclude revoked and expired)
    const qint64 nowMs = QDateTime::currentMSecsSinceEpoch();
    auto isExpiredOrRevoked = [nowMs](const QJsonObject &obj) -> bool {
        if (obj.value(QStringLiteral("revoked")).toBool(false))
            return true;
        const QJsonValue expVal = obj.value(QStringLiteral("expires_at_ms"));
        if (expVal.isDouble()) {
            const qint64 expMs = expVal.toInteger(0);
            if (expMs > 0 && nowMs >= expMs)
                return true;
        }
        return false;
    };
    QVariantList grantList;
    if (m_daemonExternal && !m_controlSocketPath.isEmpty()) {
        const QJsonObject resp = OmarchyKit::Core::UnixJsonRpcClient::call(
            m_controlSocketPath,
            QStringLiteral("grants.list"),
            QJsonObject{
                {QStringLiteral("include_revoked"), false},
                {QStringLiteral("include_expired"), false},
            },
            350);
        for (const QJsonValue &v : resp.value(QStringLiteral("result")).toObject().value(QStringLiteral("grants")).toArray()) {
            const QJsonObject gObj = v.toObject();
            if (!isExpiredOrRevoked(gObj))
                grantList.append(gObj.toVariantMap());
        }
    } else if (auto *gs = activeGrantStore()) {
        for (const StoredGrantRecord &rec : gs->listGrants(/*includeRevoked=*/false, 50, /*includeExpired=*/false)) {
            const QJsonObject gObj = rec.toJson();
            if (!isExpiredOrRevoked(gObj))
                grantList.append(gObj.toVariantMap());
        }
    }
    m_activeGrants = grantList;

    if ((!m_meshConnected || m_privacyShieldActive)
        && m_pendingExceptionGate.value(QStringLiteral("routedViaMesh")).toBool()) {
        ++m_approvalGeneration;
        m_pendingExceptionGate.clear();
        m_pendingExceptionGateBusy = false;
        emit pendingExceptionGateChanged();
    }
    if (m_meshConnected && !m_privacyShieldActive) {
        registerActiveDoorIfEligible();
        pollMeshApprovalsIfFocused();
    } else if (!m_activeDoorId.isEmpty()) {
        m_activeDoorId.clear();
        m_activeDoorMeshSocket.clear();
        m_lastDoorHeartbeatMs = 0;
    }

    syncManifestAndCardSummary();
    if (shieldChanged)
        emit privacyShieldActiveChanged();
    emit trustStateChanged();
}

void BezzController::enablePrivacyShield(const QString &tier, const QString &reason) {
    using namespace OmarchyKit::AgentMesh;
    using namespace OmarchyKit::Core;

    const QString sockPath = MeshClient::resolveSocketPath(m_meshSocketPath);
    if (sockPath.isEmpty() || !QFileInfo::exists(sockPath)) {
        m_privacyShieldError = tr("Omarchy Mesh daemon is not running");
        emit privacyShieldActiveChanged();
        emit trustStateChanged();
        if (m_backend)
            m_backend->showToast(m_privacyShieldError, QStringLiteral("warning"));
        return;
    }

    const PrivacyTier parsedTier = parsePrivacyTier(tier.trimmed().isEmpty() ? QStringLiteral("local_only") : tier.trimmed());
    const QString cleanReason = reason.trimmed().left(256);

    QString err;
    MeshClient client(sockPath);
    QJsonObject rpcResp;
    if (cleanReason.isEmpty()) {
        rpcResp = client.enablePrivacyShield(m_identity.appId, QStringLiteral("personal"), parsedTier, 1000, &err);
    } else {
        rpcResp = client.call(
            QStringLiteral("privacy.shield.enable"),
            QJsonObject{
                {QStringLiteral("shield_id"), m_identity.appId},
                {QStringLiteral("context_id"), QStringLiteral("personal")},
                {QStringLiteral("tier"), privacyTierToString(parsedTier)},
                {QStringLiteral("reason"), cleanReason},
            },
            1000,
            &err);
    }

    if (!err.isEmpty() || rpcResp.isEmpty() || rpcResp.contains(QStringLiteral("error"))) {
        const QString rpcErr = rpcResp.value(QStringLiteral("error")).toObject().value(QStringLiteral("message")).toString().trimmed();
        m_privacyShieldError = !rpcErr.isEmpty()
                                   ? rpcErr
                                   : (!err.isEmpty() ? err : tr("Mesh daemon refused Privacy Shield activation"));
        emit privacyShieldActiveChanged();
        emit trustStateChanged();
        if (m_backend)
            m_backend->showToast(m_privacyShieldError, QStringLiteral("warning"));
        return;
    }

    const bool hadError = !m_privacyShieldError.isEmpty();
    m_privacyShieldError.clear();
    const bool wasActive = m_privacyShieldActive;
    refreshTrustState();
    if (hadError && wasActive == m_privacyShieldActive)
        emit privacyShieldActiveChanged();
    if (m_backend)
        m_backend->showToast(tr("Privacy Shield enabled"), QStringLiteral("success"));
}

void BezzController::disablePrivacyShield() {
    using namespace OmarchyKit::AgentMesh;

    const QString sockPath = MeshClient::resolveSocketPath(m_meshSocketPath);
    if (sockPath.isEmpty() || !QFileInfo::exists(sockPath)) {
        m_privacyShieldError = tr("Omarchy Mesh daemon is not running");
        emit privacyShieldActiveChanged();
        emit trustStateChanged();
        if (m_backend)
            m_backend->showToast(m_privacyShieldError, QStringLiteral("warning"));
        return;
    }

    QString err;
    MeshClient client(sockPath);
    const QJsonObject rpcResp = client.disablePrivacyShield(m_identity.appId, 1000, &err);
    if (!err.isEmpty() || rpcResp.isEmpty() || rpcResp.contains(QStringLiteral("error"))) {
        const QString rpcErr = rpcResp.value(QStringLiteral("error")).toObject().value(QStringLiteral("message")).toString().trimmed();
        m_privacyShieldError = !rpcErr.isEmpty()
                                   ? rpcErr
                                   : (!err.isEmpty() ? err : tr("Mesh daemon refused Privacy Shield deactivation"));
        emit privacyShieldActiveChanged();
        emit trustStateChanged();
        if (m_backend)
            m_backend->showToast(m_privacyShieldError, QStringLiteral("warning"));
        return;
    }

    const bool hadError = !m_privacyShieldError.isEmpty();
    m_privacyShieldError.clear();
    const bool wasActive = m_privacyShieldActive;
    refreshTrustState();
    if (hadError && wasActive == m_privacyShieldActive)
        emit privacyShieldActiveChanged();
    if (m_backend)
        m_backend->showToast(tr("Privacy Shield disabled"), QStringLiteral("success"));
}

bool BezzController::mintLocalRuntimeGrant(const QString &subjectId, const QString &capabilitiesCsv,
                                           const QString &trustTier, const QString &missionId) {
    QStringList caps;
    for (const QString &part : capabilitiesCsv.split(QLatin1Char(','), Qt::SkipEmptyParts)) {
        const QString c = part.trimmed();
        if (!c.isEmpty())
            caps.append(c);
    }
    if (caps.isEmpty())
        caps << QStringLiteral("mcp:read");

    const auto herdr = omarchy::daemon::HerdrContext::detect();
    const QString cleanSubject = subjectId.trimmed().isEmpty()
                                     ? ((herdr.socketVerified && !herdr.paneId.isEmpty()) ? QStringLiteral("herdr")
                                                                                           : QStringLiteral("mcp.sock"))
                                     : subjectId.trimmed();
    const QString cleanMission = missionId.trimmed().isEmpty() ? QStringLiteral("bezz-session") : missionId.trimmed();
    const QString audience = (cleanSubject == QLatin1String("herdr") && herdr.socketVerified && !herdr.paneId.isEmpty())
                                 ? (QStringLiteral("herdr:") + herdr.paneId)
                                 : QString();

    if (m_daemonExternal && !m_controlSocketPath.isEmpty()) {
        QJsonObject params{
            {QStringLiteral("subject_id"), cleanSubject},
            {QStringLiteral("mission_id"), cleanMission},
            {QStringLiteral("trust_tier"), trustTier.trimmed().isEmpty() ? QStringLiteral("T1") : trustTier.trimmed()},
            {QStringLiteral("capabilities"), QJsonArray::fromStringList(caps)},
        };
        if (!audience.isEmpty())
            params.insert(QStringLiteral("audience"), audience);
        const QJsonObject resp = OmarchyKit::Core::UnixJsonRpcClient::call(m_controlSocketPath, QStringLiteral("grants.mint"), params, 500);
        if (resp.contains(QStringLiteral("error")))
            return false;
        refreshTrustState();
        return true;
    }

    auto *gs = activeGrantStore();
    const auto *signer = activeSigner();
    if (!gs || !signer || !signer->isValid())
        return false;

    OmarchyKit::AgentMesh::MintRuntimeGrantRequest req;
    req.issuerKind = QStringLiteral("omarchy-rocks");
    req.subjectId = cleanSubject;
    req.missionId = cleanMission;
    req.audience = audience;
    req.trustTier = trustTier.trimmed().isEmpty() ? QStringLiteral("T1") : trustTier.trimmed();
    req.capabilities = caps;
    const auto grant = gs->mintLocalGrant(req, *signer);
    if (!grant.has_value())
        return false;
    refreshTrustState();
    return true;
}

bool BezzController::revokeRuntimeGrant(const QString &grantId, const QString &reason) {
    const QString cleanId = grantId.trimmed();
    if (cleanId.isEmpty())
        return false;

    bool ok = false;
    if (m_daemonExternal && !m_controlSocketPath.isEmpty()) {
        const QJsonObject resp = OmarchyKit::Core::UnixJsonRpcClient::call(
            m_controlSocketPath,
            QStringLiteral("grants.revoke"),
            QJsonObject{{QStringLiteral("grant_id"), cleanId}, {QStringLiteral("reason"), reason}},
            500);
        ok = resp.value(QStringLiteral("result")).toObject().value(QStringLiteral("ok")).toBool(false);
    } else if (auto *gs = activeGrantStore()) {
        const auto res = gs->revokeGrant(cleanId, reason, activeSigner());
        ok = res.ok;
    }
    if (ok) {
        refreshTrustState();
        if (m_backend)
            m_backend->showToast(tr("Revoked runtime grant %1").arg(cleanId), QStringLiteral("success"));
    }
    return ok;
}

QVariantMap BezzController::pollMeshInbox() {
    if (m_meshSocketPath.isEmpty() || !QFileInfo::exists(m_meshSocketPath))
        return {{QStringLiteral("ok"), false}, {QStringLiteral("error"), QStringLiteral("mesh_unavailable")}};
    QString err;
    OmarchyKit::AgentMesh::MeshClient client(m_meshSocketPath);
    const QJsonObject rpcResp = client.meshPoll({}, 500, &err);
    if (!err.isEmpty() || rpcResp.isEmpty())
        return {{QStringLiteral("ok"), false}, {QStringLiteral("error"), err.isEmpty() ? QStringLiteral("mesh_empty_response") : err}};
    if (rpcResp.contains(QStringLiteral("error")))
        return {{QStringLiteral("ok"), false}, {QStringLiteral("error"), rpcResp.value(QStringLiteral("error")).toObject().value(QStringLiteral("message")).toString()}};
    const QJsonObject payload = rpcResp.contains(QStringLiteral("result")) && rpcResp.value(QStringLiteral("result")).isObject()
                                    ? rpcResp.value(QStringLiteral("result")).toObject()
                                    : rpcResp;
    QVariantMap out = payload.toVariantMap();
    out.insert(QStringLiteral("ok"), true);
    return out;
}

bool BezzController::sendMeshMessage(const QVariantMap &params) {
    if (m_meshSocketPath.isEmpty() || !QFileInfo::exists(m_meshSocketPath))
        return false;
    QString err;
    OmarchyKit::AgentMesh::MeshClient client(m_meshSocketPath);
    const QJsonObject rpcResp = client.meshSend(QJsonObject::fromVariantMap(params), 500, &err);
    return err.isEmpty() && !rpcResp.isEmpty() && !rpcResp.contains(QStringLiteral("error"));
}

QVariantMap BezzController::fetchSignedAgentCard() {
    if (m_daemonExternal && !m_controlSocketPath.isEmpty()) {
        const QJsonObject resp = OmarchyKit::Core::UnixJsonRpcClient::call(
            m_controlSocketPath, QStringLiteral("agents.card"), QJsonObject{}, 500);
        return resp.value(QStringLiteral("result")).toObject().toVariantMap();
    }
    if (m_daemon && m_daemon->isRunning())
        return m_daemon->signedAgentCard().toVariantMap();
    const auto *signer = activeSigner();
    if (!signer || !signer->isValid())
        return {};
    const QString acpSock = m_acpSocketPath.isEmpty() ? (m_runtimeDir + QStringLiteral("/acp.sock")) : m_acpSocketPath;
    return OmarchyKit::AgentMesh::AgentsDirProjection::projectCombinedWellKnownCard(
               m_agentsDir, *signer, QStringLiteral("Omarchy Rocks — Bezz"), QStringLiteral("unix://") + acpSock)
        .toVariantMap();
}

void BezzController::registerActiveDoorIfEligible() {
    if (!m_meshConnected || m_meshSocketPath.isEmpty() || !QFileInfo::exists(m_meshSocketPath)
        || isPrivacyShieldBlockingEgress())
        return;
    const bool uiVisible = m_forceTrustedUiInTests || (m_trustedUiWindow && m_trustedUiWindow->isVisible());
    if (!uiVisible)
        return;

    const qint64 nowMs = QDateTime::currentMSecsSinceEpoch();
    OmarchyKit::AgentMesh::MeshClient client(m_meshSocketPath);
    QString err;

    if (!m_activeDoorId.isEmpty() && m_activeDoorMeshSocket == m_meshSocketPath) {
        if (nowMs - m_lastDoorHeartbeatMs < 8000)
            return;
        const QJsonObject hb = client.doorHeartbeat(m_activeDoorId, 30000, 250, &err);
        if (err.isEmpty() && !hb.isEmpty() && !hb.contains(QStringLiteral("error"))
            && hb.value(QStringLiteral("result")).toObject().value(QStringLiteral("ok")).toBool(false)) {
            m_lastDoorHeartbeatMs = nowMs;
            return;
        }
        m_activeDoorId.clear();
        m_activeDoorMeshSocket.clear();
        m_lastDoorHeartbeatMs = 0;
    }

    // This host currently owns only the personal context. Do not advertise
    // a presenter to a broker whose challenges the UI cannot consume.
    const auto report = client.health(300, &err);
    const auto health = report.value("result").toObject();
    if (!err.isEmpty() || report.contains("error") || report.value("jsonrpc") != "2.0"
        || report.value("id").toInteger() != 1 || health.value("service") != "omarchy-meshd"
        || health.value("status") != "healthy" || health.value("active_context_id") != "personal"
        || !health.value("capabilities").toObject().value("approval_movable_v2").toBool())
        return;
    const QString desiredDoorId = QStringLiteral("door_rocks_%1").arg(::getpid());
    const QJsonObject regResp = client.doorRegister(
        QJsonObject{
            {QStringLiteral("door_id"), desiredDoorId},
            {QStringLiteral("context_id"), QStringLiteral("personal")},
            {QStringLiteral("app_id"), m_identity.appId},
            {QStringLiteral("window_class"), m_identity.appId},
            {QStringLiteral("surface_kind"), QStringLiteral("desktop_app")},
            {QStringLiteral("supports_tier1"), true},
            {QStringLiteral("supports_tier2"), true},
            {QStringLiteral("ttl_ms"), 30000},
        },
        300,
        &err);
    if (!err.isEmpty() || regResp.isEmpty() || regResp.contains(QStringLiteral("error")))
        return;

    const QJsonObject resObj = regResp.value(QStringLiteral("result")).toObject();
    if (!resObj.value(QStringLiteral("ok")).toBool(false))
        return;

    const QString assignedId = resObj.value(QStringLiteral("door")).toObject().value(QStringLiteral("door_id")).toString(desiredDoorId);
    m_activeDoorId = assignedId;
    m_activeDoorMeshSocket = m_meshSocketPath;
    m_lastDoorHeartbeatMs = nowMs;
}

void BezzController::unregisterActiveDoor() {
    if (m_pendingExceptionGate.value(QStringLiteral("routedViaMesh")).toBool()) {
        ++m_approvalGeneration;
        m_pendingExceptionGate.clear();
        m_pendingExceptionGateBusy = false;
        emit pendingExceptionGateChanged();
    }
    if (!m_activeDoorId.isEmpty() && !m_activeDoorMeshSocket.isEmpty() && QFileInfo::exists(m_activeDoorMeshSocket)) {
        QString err;
        OmarchyKit::AgentMesh::MeshClient client(m_activeDoorMeshSocket);
        (void)client.doorUnregister(m_activeDoorId, 250, &err);
    }
    m_activeDoorId.clear();
    m_activeDoorMeshSocket.clear();
    m_lastDoorHeartbeatMs = 0;
}

bool BezzController::isDoorFocusedForPolling() const {
    return m_forceTrustedUiInTests
           || (m_trustedUiWindow && m_trustedUiWindow->isVisible() && m_trustedUiWindow->isActive());
}

void BezzController::pollMeshApprovals() {
    pollMeshApprovalsIfFocused();
}

void BezzController::pollMeshApprovalsIfFocused() {
    if (!m_meshConnected || m_activeDoorId.isEmpty() || !isDoorFocusedForPolling() || isPrivacyShieldBlockingEgress()
        || m_meshSocketPath.isEmpty() || m_activeDoorMeshSocket != m_meshSocketPath
        || !QFileInfo::exists(m_meshSocketPath) || m_pendingExceptionGateBusy || m_approvalPollBusy)
        return;
    const QString socket = m_meshSocketPath;
    const QString door = m_activeDoorId;
    const auto generation = m_approvalGeneration;
    m_approvalPollBusy = true;
    runGateRpc(this, [socket, door] {
        return OmarchyKit::AgentMesh::MeshClient(socket).approvalPoll(door, 20, 300);
    }, [this, socket, door, generation](const QJsonObject &reply) {
        m_approvalPollBusy = false;
        if (generation != m_approvalGeneration || !m_meshConnected || m_meshSocketPath != socket
            || m_activeDoorId != door || !isDoorFocusedForPolling() || isPrivacyShieldBlockingEgress()
            || m_pendingExceptionGateBusy || reply.contains(QStringLiteral("error")))
            return;
        const auto rows = reply.value(QStringLiteral("result")).toObject().value(QStringLiteral("approvals"));
        if (rows.isArray())
            presentMeshApprovals(rows.toArray());
    });
}

void BezzController::presentMeshApprovals(const QJsonArray &approvals) {
    const bool currentIsMesh = m_pendingExceptionGate.value(QStringLiteral("routedViaMesh")).toBool();
    if (approvals.isEmpty()) {
        if (currentIsMesh && !m_pendingExceptionGate.isEmpty()) {
            m_pendingExceptionGate.clear();
            emit pendingExceptionGateChanged();
        }
        return;
    }
    // Never clobber an active local gate with a mesh approval.
    if (!m_pendingExceptionGate.isEmpty() && !currentIsMesh)
        return;

    const QJsonObject first = approvals.first().toObject();
    const QString approvalId = first.value(QStringLiteral("approval_id")).toString().trimmed();
    const qint64 presentation = first.value(QStringLiteral("generation")).toInteger();
    if (currentIsMesh && (presentation != m_pendingExceptionGate.value(QStringLiteral("presentationGeneration")).toLongLong()
                          || approvalId != m_pendingExceptionGate.value(QStringLiteral("approvalId")).toString()
                          || first.value(QStringLiteral("challenge_id")).toString() != m_pendingExceptionGate.value(QStringLiteral("challengeId")).toString()
                          || first.value(QStringLiteral("proposal_digest")).toString() != m_pendingExceptionGate.value(QStringLiteral("proposalDigest")).toString()
                          || first.value(QStringLiteral("nonce")).toString() != m_pendingExceptionGate.value(QStringLiteral("nonce")).toString())) {
        // A slot can move away and return between polls. Dismiss the old sheet
        // before presenting the next generation so it must arm again.
        m_pendingExceptionGate.clear();
        emit pendingExceptionGateChanged();
        return;
    }
    if (presentation < 1 || first.value("context_id") != "personal" || approvalId.isEmpty() || first.value(QStringLiteral("routed_door_id")).toString() != m_activeDoorId
        || first.value(QStringLiteral("status")).toString() != QLatin1String("pending")
        || first.value(QStringLiteral("challenge_id")).toString().isEmpty()
        || first.value(QStringLiteral("nonce")).toString().isEmpty()
        || first.value(QStringLiteral("proposal_digest")).toString().size() != 64
        || first.value(QStringLiteral("expires_at_ms")).toInteger() <= QDateTime::currentMSecsSinceEpoch())
        return;
    if (currentIsMesh && m_pendingExceptionGate.value(QStringLiteral("approvalId")).toString() == approvalId)
        return;

    const QString gateTier = first.value(QStringLiteral("gate_tier")).toString();
    if (gateTier != QLatin1String("session_batch_grant") && gateTier != QLatin1String("exception_gate"))
        return;
    const bool isBatch = (gateTier == QLatin1String("session_batch_grant"));
    const QString actionKind = first.value(QStringLiteral("action_kind")).toString();
    const QString summary = first.value(QStringLiteral("summary")).toString().trimmed();
    const qint64 createdMs = first.value(QStringLiteral("created_at_ms")).toInteger(0);
    const qint64 expiresMs = first.value(QStringLiteral("expires_at_ms")).toInteger(0);
    const qint64 nowMs = QDateTime::currentMSecsSinceEpoch();
    const int ttlSec = (expiresMs > nowMs)
                           ? static_cast<int>((expiresMs - nowMs) / 1000)
                           : ((expiresMs > createdMs && createdMs > 0) ? static_cast<int>((expiresMs - createdMs) / 1000) : 0);
    QStringList scopeList;
    for (const QJsonValue &sv : first.value(QStringLiteral("scopes")).toArray()) {
        const QString s = sv.toString().trimmed();
        if (!s.isEmpty())
            scopeList.append(s);
    }

    m_pendingExceptionGate = QVariantMap{
        {QStringLiteral("approvalId"), approvalId},
        {QStringLiteral("routedViaMesh"), true},
        {QStringLiteral("presentationGeneration"), presentation},
        {QStringLiteral("routedDoorId"), m_activeDoorId},
        {QStringLiteral("expiresAtMs"), expiresMs},
        {QStringLiteral("proposalDigest"), first.value(QStringLiteral("proposal_digest")).toString()},
        {QStringLiteral("challengeId"), first.value(QStringLiteral("challenge_id")).toString()},
        {QStringLiteral("nonce"), first.value(QStringLiteral("nonce")).toString()},
        {QStringLiteral("gateTier"), gateTier},
        {QStringLiteral("originApp"), first.value(QStringLiteral("origin_app")).toString()},
        {QStringLiteral("targetApp"), first.value(QStringLiteral("target_app")).toString()},
        {QStringLiteral("maxOps"), first.value(QStringLiteral("max_ops")).toInt(isBatch ? 1 : 0)},
        {QStringLiteral("ttlSec"), ttlSec},
        {QStringLiteral("title"), isBatch ? tr("Approve Session Batch Grant?") : tr("Approve Destructive Action?")},
        {QStringLiteral("reason"), !summary.isEmpty()
                                       ? summary
                                       : (isBatch
                                              ? tr("Explicit operator approval is required for batch action \"%1\".").arg(actionKind)
                                              : tr("Explicit operator approval is required for destructive action \"%1\".").arg(actionKind))},
        {QStringLiteral("toolName"), actionKind},
        {QStringLiteral("riskClass"), first.value(QStringLiteral("risk_class")).toString(isBatch ? QStringLiteral("write") : QStringLiteral("destructive"))},
        {QStringLiteral("contextId"), first.value(QStringLiteral("context_id")).toString(QStringLiteral("personal"))},
        {QStringLiteral("scope"), scopeList.join(QStringLiteral(", "))},
        {QStringLiteral("digestShort"), first.value(QStringLiteral("proposal_digest")).toString().left(12)},
        {QStringLiteral("error"), QString()},
    };
    m_pendingExceptionGateBusy = false;
    emit pendingExceptionGateChanged();
}

void BezzController::queueExceptionGateFromActionGate(const QString &challengeId, const QString &toolName,
                                                      const QJsonObject &args) {
    auto *gate = activeActionGate();
    if (!gate || challengeId.isEmpty())
        return;
    const auto ch = gate->getChallenge(challengeId);
    if (!ch.has_value() || ch->status != QLatin1String("pending"))
        return;

    if (!toolName.isEmpty() && !args.isEmpty())
        m_localDeferredGates.insert(challengeId, DeferredGateProposal{toolName, args});

    const QString effectiveTool = toolName.isEmpty() ? ch->actionKind : toolName;
    const QString gateTierStr = OmarchyKit::AgentMesh::gateTierToString(ch->tier);
    const bool isBatch = (ch->tier == OmarchyKit::AgentMesh::GateTier::SessionBatchGrant);
    const QString originApp = ch->originApp.isEmpty() ? m_identity.appId : ch->originApp;
    const QString targetApp = ch->targetApp.isEmpty() ? m_identity.appId : ch->targetApp;
    const int maxOps = ch->maxOps > 0 ? ch->maxOps : (isBatch ? 5 : 1);
    const qint64 ttlMs = (ch->expiresAtMs > ch->createdAtMs)
                             ? (ch->expiresAtMs - ch->createdAtMs)
                             : OmarchyKit::AgentMesh::ActionGate::kDefaultChallengeTtlMs;
    const int ttlSec = static_cast<int>(qMax<qint64>(1, ttlMs / 1000));
    const QString friendlyReason = isBatch
                                       ? tr("Explicit operator approval is required for batch action \"%1\".").arg(effectiveTool)
                                       : tr("Explicit operator approval is required for destructive action \"%1\".").arg(effectiveTool);

    // The original local ActionGate is the only owner of this challenge.
    // approval.create mints a different nonce and cannot redeem local work.
    QVariantMap gateView{
        {QStringLiteral("challengeId"), ch->challengeId},
        {QStringLiteral("nonce"), ch->nonce},
        {QStringLiteral("gateTier"), gateTierStr},
        {QStringLiteral("originApp"), originApp},
        {QStringLiteral("targetApp"), targetApp},
        {QStringLiteral("maxOps"), isBatch ? maxOps : 0},
        {QStringLiteral("ttlSec"), ttlSec},
        {QStringLiteral("title"), isBatch ? tr("Approve Session Batch Grant?") : tr("Approve Destructive Action?")},
        {QStringLiteral("reason"), friendlyReason},
        {QStringLiteral("toolName"), effectiveTool},
        {QStringLiteral("riskClass"), ch->riskClass},
        {QStringLiteral("contextId"), ch->contextId},
        {QStringLiteral("scope"), ch->scope},
        {QStringLiteral("digestShort"), ch->proposalDigest.left(12)},
        {QStringLiteral("targetArgs"), args.toVariantMap()},
        {QStringLiteral("error"), QString()},
    };
    gateView.insert(QStringLiteral("routedViaMesh"), false);
    gateView.insert(QStringLiteral("forwardingSupported"), false);
    ++m_approvalGeneration;
    m_pendingExceptionGate = gateView;
    m_pendingExceptionGateBusy = false;
    emit pendingExceptionGateChanged();
}

bool BezzController::triggerExceptionGateForTool(const QString &toolName, const QVariantMap &args, const QString &summary) {
    const QJsonObject argsObj = QJsonObject::fromVariantMap(args);
    const QString cleanTool = toolName.trimmed();
    if (cleanTool == QLatin1String("bezz_publish_playlist"))
        return false; // Publishing requires an MCP request and its own async result channel.
    const QString effSummary = summary.isEmpty() ? QStringLiteral("Trusted UI approval required") : summary;

    if (m_daemon && m_daemon->isRunning()) {
        const auto selfProv = selfTrustedUiProvenance();
        if (!selfProv.verified || !selfProv.isTrustedUiScope)
            return false;
        const QJsonObject resp = m_daemon->dispatchControlRpc(
            QStringLiteral("gate.challenge"),
            QJsonObject{
                {QStringLiteral("tier"), QStringLiteral("exception_gate")},
                {QStringLiteral("action_kind"), cleanTool},
                {QStringLiteral("risk_class"), QStringLiteral("destructive")},
                {QStringLiteral("context_id"), QStringLiteral("personal")},
                {QStringLiteral("scope"), QStringLiteral("mcp.tool:") + cleanTool},
                {QStringLiteral("summary"), effSummary},
                {QStringLiteral("payload"), argsObj},
            },
            1,
            selfProv);
        return !resp.contains(QStringLiteral("error"));
    }

    auto *gate = activeActionGate();
    if (!gate)
        return false;
    OmarchyKit::AgentMesh::GateChallengeRequest req;
    req.tier = OmarchyKit::AgentMesh::GateTier::ExceptionGate;
    req.actionKind = cleanTool;
    req.riskClass = QStringLiteral("destructive");
    req.contextId = QStringLiteral("personal");
    req.scope = QStringLiteral("mcp.tool:") + req.actionKind;
    req.summary = effSummary;
    req.payload = argsObj;
    const auto ch = gate->createChallenge(req);
    queueExceptionGateFromActionGate(ch.challengeId, req.actionKind, argsObj);
    return true;
}

bool BezzController::approveExceptionGate(const QString &proposalId, const QString &nonce, const QString &authMethod) {
    return resolvePendingGate(proposalId, nonce, OmarchyKit::AgentMesh::GateResolutionAction::Approve, authMethod);
}

bool BezzController::denyExceptionGate(const QString &proposalId, const QString &nonce) {
    return resolvePendingGate(proposalId, nonce, OmarchyKit::AgentMesh::GateResolutionAction::Deny, {});
}

void BezzController::cancelExceptionGate(const QString &proposalId) {
    const QString nonce = m_pendingExceptionGate.value(QStringLiteral("nonce")).toString();
    if (!resolvePendingGate(proposalId, nonce, OmarchyKit::AgentMesh::GateResolutionAction::Cancel, {})
        && !m_pendingExceptionGateBusy && !proposalId.isEmpty()
        && m_pendingExceptionGate.value(QStringLiteral("challengeId")).toString() == proposalId) {
        // Dismiss the local view only. Never mark a disconnected or expired
        // request approved, or dismiss the next item selected by the daemon.
        m_pendingExceptionGate.clear();
        emit pendingExceptionGateChanged();
    }
}

bool BezzController::resolvePendingGate(const QString &proposalId, const QString &nonce,
                                        OmarchyKit::AgentMesh::GateResolutionAction action, const QString &authMethod) {
    using namespace OmarchyKit::AgentMesh;
    const QString cid = proposalId.trimmed();
    if (m_pendingExceptionGateBusy || cid.isEmpty() || nonce.isEmpty()
        || m_pendingExceptionGate.value(QStringLiteral("challengeId")).toString() != cid
        || m_pendingExceptionGate.value(QStringLiteral("nonce")).toString() != nonce)
        return false;

    const bool approve = action == GateResolutionAction::Approve;
    const bool cancel = action == GateResolutionAction::Cancel;
    const QString decision = approve ? QStringLiteral("approve") : cancel ? QStringLiteral("cancel") : QStringLiteral("deny");
    QJsonObject request{
        {QStringLiteral("nonce"), nonce},
        {QStringLiteral("decision"), decision},
    };
    if (!authMethod.isEmpty())
        request.insert(QStringLiteral("auth_method"), authMethod);
    const auto uiProv = selfTrustedUiProvenance();
    const bool mesh = m_pendingExceptionGate.value(QStringLiteral("routedViaMesh")).toBool();
    if (mesh || m_daemonExternal) {
        const QString socket = mesh ? m_meshSocketPath : m_controlSocketPath;
        if (socket.isEmpty() || !QFileInfo::exists(socket))
            return false;
        const QString approvalId = m_pendingExceptionGate.value(QStringLiteral("approvalId")).toString();
        const QString digest = m_pendingExceptionGate.value(QStringLiteral("proposalDigest")).toString();
        const QString door = m_activeDoorId;
        if (mesh) {
            if (!uiProv.verified || !uiProv.isTrustedUiScope || !isDoorFocusedForPolling()
                || !m_meshConnected || isPrivacyShieldBlockingEgress() || approvalId.isEmpty()
                || door.isEmpty() || m_activeDoorMeshSocket != socket
                || door != m_pendingExceptionGate.value(QStringLiteral("routedDoorId")).toString()
                || m_pendingExceptionGate.value(QStringLiteral("expiresAtMs")).toLongLong() <= QDateTime::currentMSecsSinceEpoch())
                return false;
            request.insert(QStringLiteral("approval_id"), approvalId);
            request.insert(QStringLiteral("door_id"), door);
            request.insert(QStringLiteral("context_id"), QStringLiteral("personal"));
            request.insert(QStringLiteral("generation"), m_pendingExceptionGate.value(QStringLiteral("presentationGeneration")).toLongLong());
            request.insert(QStringLiteral("proposal_digest"), digest);
        } else {
            request.insert(QStringLiteral("challenge_id"), cid);
        }
        const auto generation = ++m_approvalGeneration;
        m_pendingExceptionGateBusy = true;
        m_pendingExceptionGate.remove(QStringLiteral("error"));
        emit pendingExceptionGateChanged();
        runGateRpc(this, [socket, request, mesh, approvalId, lockDir = m_lockDir] {
            if (!mesh)
                return OmarchyKit::Core::UnixJsonRpcClient::call(socket, QStringLiteral("gate.resolve"), request, 1000);
            if (!lockDir.isEmpty() && PrivacyShieldLock::inspectLockDir(lockDir, false).shieldActive)
                return QJsonObject{};
            MeshClient client(socket);
            const auto reply = client.approvalResolve(request, 1000);
            if (reply.value(QStringLiteral("result")).toObject().value(QStringLiteral("ok")).toBool())
                return reply;
            // A timeout can follow a durable decision. Never replay the action.
            const auto status = client.approvalStatus(approvalId, 500);
            const auto state = status.value("result").toObject();
            if (state.value("generation") != request.value("generation")
                || state.value("proposal_digest") != request.value("proposal_digest")
                || state.value("routed_door_id") != request.value("door_id"))
                return QJsonObject{};
            return status;
        }, [this, cid, generation, mesh, approvalId, approve, cancel, digest, door](const QJsonObject &reply) {
            if (generation != m_approvalGeneration)
                return;
            m_pendingExceptionGateBusy = false;
            const auto result = reply.value(QStringLiteral("result")).toObject();
            bool ok = !reply.contains(QStringLiteral("error")) && result.value(QStringLiteral("ok")).toBool()
                      && result.value(QStringLiteral("challenge_id")).toString() == cid;
            if (mesh) {
                const auto handback = result.value(QStringLiteral("handback")).toObject();
                const QString expected = approve ? QStringLiteral("approved")
                                                 : cancel ? QStringLiteral("cancelled") : QStringLiteral("denied");
                ok = ok && result.value(QStringLiteral("approval_id")).toString() == approvalId
                     && result.value(QStringLiteral("status")).toString() == expected
                     && handback.value(QStringLiteral("approval_id")).toString() == approvalId
                     && handback.value(QStringLiteral("challenge_id")).toString() == cid
                     && handback.value(QStringLiteral("decision")).toString() == expected
                     && handback.value(QStringLiteral("proposal_digest")).toString() == digest
                     && handback.value(QStringLiteral("decided_by_door_id")).toString() == door;
                // This door displays the decision. It never imports another app's authority.
            } else {
                ok = ok && result.value(QStringLiteral("allowed")).isBool()
                     && result.value(QStringLiteral("allowed")).toBool() == approve;
            }
            const auto details = reply.value(QStringLiteral("error")).toObject().value(QStringLiteral("data")).toObject();
            const bool retired = !mesh && details.value(QStringLiteral("terminal")).toBool()
                                 && details.value(QStringLiteral("challenge_id")).toString() == cid;
            if (ok || retired)
                m_pendingExceptionGate.clear();
            else
                m_pendingExceptionGate.insert(QStringLiteral("error"), tr("Approval could not be confirmed."));
            emit pendingExceptionGateChanged();
        });
        return true;
    }

    if (m_daemon && m_daemon->isRunning()) {
        request.insert(QStringLiteral("challenge_id"), cid);
        const auto reply = m_daemon->dispatchControlRpc(QStringLiteral("gate.resolve"), request, 1, uiProv);
        const auto result = reply.value(QStringLiteral("result")).toObject();
        if (reply.contains(QStringLiteral("error")) || !result.value(QStringLiteral("ok")).toBool()
            || result.value(QStringLiteral("allowed")).toBool() != approve)
            return false;
    } else {
        auto *gate = activeActionGate();
        if (!gate)
            return false;
        const auto existing = gate->getChallenge(cid);
        if (!existing.has_value()) {
            m_localDeferredGates.remove(cid);
            m_pendingExceptionGate.clear();
            emit pendingExceptionGateChanged();
            return false;
        }
        const auto verdict = existing->tier == GateTier::SessionBatchGrant
            ? gate->resolveSessionBatchGrant(cid, nonce, action, uiProv, authMethod, /*allowCliOptIn=*/false)
            : gate->resolveExceptionGate(cid, nonce, action, uiProv, authMethod);
        if (!verdict.ok || verdict.allowed != approve) {
            const auto current = gate->getChallenge(cid);
            if (!current || current->status != QLatin1String("pending")) {
                m_localDeferredGates.remove(cid);
                m_pendingExceptionGate.clear();
            } else {
                m_pendingExceptionGate.insert(QStringLiteral("error"), tr("Approval could not be confirmed."));
            }
            emit pendingExceptionGateChanged();
            return false;
        }
        const auto prop = m_localDeferredGates.take(cid);
        if (approve && existing->tier == GateTier::ExceptionGate && !prop.toolName.isEmpty()
            && gate->checkMcpToolCallSpoofGuard(GateTier::ExceptionGate, prop.toolName, prop.args,
                                                 uiProv, cid, verdict.proposalDigest).allowed)
            executeDeferredGateTool(prop.toolName, prop.args);
    }
    if (m_pendingExceptionGate.value(QStringLiteral("challengeId")).toString() == cid) {
        m_pendingExceptionGate.clear();
        emit pendingExceptionGateChanged();
    }
    return true;
}

void BezzController::triggerInlineElicitation(const QString &mode, const QString &title,
                                              const QString &message, const QVariantMap &payload) {
    const QString eid = QStringLiteral("el_") + QString::fromLatin1(OmarchyKit::Crypto::randomBytes(8).toHex());
    QVariantMap out{
        {QStringLiteral("elicitationId"), eid},
        {QStringLiteral("mode"), mode == QLatin1String("url") ? QStringLiteral("url") : QStringLiteral("form")},
        {QStringLiteral("title"), title},
        {QStringLiteral("message"), message},
        {QStringLiteral("requestedSchema"), payload.value(QStringLiteral("requestedSchema")).toMap()},
        {QStringLiteral("url"), payload.value(QStringLiteral("url")).toString()},
        {QStringLiteral("uiLocalOnly"), true},
    };
    m_pendingElicitation = out;
    emit pendingElicitationChanged();
}

bool BezzController::respondElicitation(const QString &elicitationId, const QString &action, const QVariantMap &content) {
    const QString eid = elicitationId.trimmed();
    if (eid.isEmpty())
        return false;

    if (m_pendingElicitation.value(QStringLiteral("elicitationId")).toString() == eid
        && m_pendingElicitation.value(QStringLiteral("uiLocalOnly")).toBool()) {
        m_pendingElicitation.clear();
        emit pendingElicitationChanged();
        return true;
    }

    const QJsonObject rpcReq{
        {QStringLiteral("jsonrpc"), QStringLiteral("2.0")},
        {QStringLiteral("id"), 1},
        {QStringLiteral("method"), QStringLiteral("elicitation/respond")},
        {QStringLiteral("params"),
         QJsonObject{
             {QStringLiteral("elicitationId"), eid},
             {QStringLiteral("action"), action},
             {QStringLiteral("content"), QJsonObject::fromVariantMap(content)},
         }},
    };

    QJsonObject resp;
    if (m_daemonExternal && !m_controlSocketPath.isEmpty()) {
        resp = OmarchyKit::Core::UnixJsonRpcClient::call(
            m_controlSocketPath, QStringLiteral("elicitation.respond"), rpcReq.value(QStringLiteral("params")).toObject(), 500);
    } else if (m_daemon && m_daemon->isRunning()) {
        const auto uiProv = selfTrustedUiProvenance();
        resp = m_daemon->dispatchControlRpc(QStringLiteral("elicitation.respond"), rpcReq.value(QStringLiteral("params")), 1, uiProv);
    } else {
        OmarchyKit::AgentMesh::McpRequestContext ctx;
        ctx.protocolVersion = QString::fromLatin1(OmarchyKit::AgentMesh::kMcpVersion2026);
        resp = m_mcp.rawServer().handleJsonRpc(rpcReq, ctx);
    }

    if (resp.contains(QStringLiteral("error"))
        || !resp.value(QStringLiteral("result")).toObject().value(QStringLiteral("ok")).toBool(false)) {
        return false;
    }

    m_pendingElicitation.clear();
    emit pendingElicitationChanged();
    return true;
}

QVariantMap BezzController::dropScreeningMarker(const QString &verdict,
                                                const QString &category,
                                                const QString &note,
                                                qint64 rangeEndMs,
                                                const QString &targetStudioApp,
                                                const QString &cubicleThreadId,
                                                const QString &assetSha256,
                                                qint64 timecodeMs) {
    if (!m_vault) {
        return {
            {QStringLiteral("ok"), false},
            {QStringLiteral("error"), QStringLiteral("vault_unavailable")},
        };
    }

    QString resolvedSha = assetSha256.trimmed().toLower();
    if (resolvedSha.isEmpty() && !m_vault->activeVaultPath().isEmpty()) {
        resolvedSha = m_vault->resolveSha256ByVaultPath(m_vault->activeVaultPath());
    }

    static const QRegularExpression kHex64Re(QStringLiteral("\\A[0-9a-f]{64}\\z"));
    if (!kHex64Re.match(resolvedSha).hasMatch()) {
        return {
            {QStringLiteral("ok"), false},
            {QStringLiteral("error"), QStringLiteral("missing_or_invalid_asset_sha256")},
        };
    }

    const qint64 effectiveTimecodeMs = (timecodeMs >= 0)
                                           ? timecodeMs
                                           : (m_backend ? qMax<qint64>(0, m_backend->mediaPositionMs()) : 0);
    OmarchyKit::Crypto::ScreeningMarkerV1 marker;
    marker.markerId = QStringLiteral("sm_") + QString::fromLatin1(OmarchyKit::Crypto::randomBytes(12).toHex());
    marker.createdAt = QDateTime::currentDateTimeUtc().toString(Qt::ISODate);
    marker.authorKid = (m_linkedPlaylists && !m_linkedPlaylists->localDeviceKid().isEmpty())
                           ? m_linkedPlaylists->localDeviceKid()
                           : QStringLiteral("local-bezz");
    marker.assetSha256 = resolvedSha;
    marker.timecodeMs = effectiveTimecodeMs;
    if (rangeEndMs > effectiveTimecodeMs)
        marker.rangeEndMs = rangeEndMs;
    marker.category = category.trimmed().isEmpty() ? QStringLiteral("general") : category.trimmed().toLower();
    marker.verdict = verdict.trimmed().isEmpty() ? QStringLiteral("note") : verdict.trimmed().toLower();
    marker.note = note.trimmed();
    if (!targetStudioApp.trimmed().isEmpty())
        marker.targetStudioApp = targetStudioApp.trimmed();
    if (!cubicleThreadId.trimmed().isEmpty())
        marker.cubicleThreadId = cubicleThreadId.trimmed();

    QString err;
    const auto validated = OmarchyKit::Crypto::ScreeningMarkerV1::fromJson(marker.toJson(), &err);
    if (!validated.has_value()) {
        return {
            {QStringLiteral("ok"), false},
            {QStringLiteral("error"), err.isEmpty() ? QStringLiteral("invalid_screening_marker") : err},
        };
    }

    const QString markersDir = QDir(m_vault->vaultRootPath()).filePath(QStringLiteral("screening-markers"));
    if (!QDir().mkpath(markersDir)) {
        return {
            {QStringLiteral("ok"), false},
            {QStringLiteral("error"), QStringLiteral("failed_to_create_markers_dir")},
        };
    }
    const QString markerPath = QDir(markersDir).filePath(validated->markerId + QStringLiteral(".json"));
    const QByteArray jsonBytes = QJsonDocument(validated->toJson()).toJson(QJsonDocument::Indented);
    if (!OmarchyKit::Core::FsUtil::writeAtomicFile(markerPath, jsonBytes, /*ownerOnly=*/true, &err)) {
        return {
            {QStringLiteral("ok"), false},
            {QStringLiteral("error"), err.isEmpty() ? QStringLiteral("failed_to_write_marker") : err},
        };
    }

    return {
        {QStringLiteral("ok"), true},
        {QStringLiteral("markerId"), validated->markerId},
        {QStringLiteral("assetSha256"), validated->assetSha256},
        {QStringLiteral("marker"), validated->toJson().toVariantMap()},
    };
}

bool BezzController::isPrivacyShieldBlockingEgress() const {
    return m_privacyShieldActive
           || (m_vault && m_vault->isPrivacyShieldBlockingEgress())
           || (m_linkedPlaylists && m_linkedPlaylists->isPrivacyShieldBlockingEgress())
           || (!m_lockDir.isEmpty()
               && OmarchyKit::AgentMesh::PrivacyShieldLock::inspectLockDir(m_lockDir, /*unlinkStale=*/false).shieldActive);
}

QJsonObject BezzController::verifyRemoteMeshAuthorityGrant(const QString &action, const QJsonObject &intent,
                                                           const QJsonObject &envelope, bool *verifiedOut) {
    if (verifiedOut)
        *verifiedOut = false;

    QJsonArray chainArr = intent.value(QStringLiteral("authority_grant_chain")).toArray();
    if (chainArr.isEmpty())
        chainArr = intent.value(QStringLiteral("_meta")).toObject().value(QStringLiteral("authority_grant_chain")).toArray();
    if (chainArr.isEmpty())
        chainArr = intent.value(QStringLiteral("handback")).toObject().value(QStringLiteral("grant_chain")).toArray();
    if (chainArr.isEmpty()) {
        return {
            {QStringLiteral("ok"), false},
            {QStringLiteral("action"), action},
            {QStringLiteral("error"), QStringLiteral("remote_mesh_approval_required")},
        };
    }

    if (chainArr.size() > OmarchyKit::Crypto::DelegationChainVerifier::kMaxDelegationDepth) {
        return {
            {QStringLiteral("ok"), false},
            {QStringLiteral("action"), action},
            {QStringLiteral("error"), QStringLiteral("delegation_depth_exceeded")},
        };
    }

    QVector<OmarchyKit::Crypto::AuthorityGrantV1> chain;
    chain.reserve(chainArr.size());
    for (const QJsonValue &gv : chainArr) {
        if (!gv.isObject()) {
            return {
                {QStringLiteral("ok"), false},
                {QStringLiteral("action"), action},
                {QStringLiteral("error"), QStringLiteral("invalid_authority_grant_chain")},
            };
        }
        QString parseErr;
        const auto parsed = OmarchyKit::Crypto::AuthorityGrantV1::fromJson(gv.toObject(), &parseErr);
        if (!parsed.has_value()) {
            return {
                {QStringLiteral("ok"), false},
                {QStringLiteral("action"), action},
                {QStringLiteral("error"), QStringLiteral("invalid_authority_grant_chain")},
                {QStringLiteral("reason"), parseErr},
            };
        }
        chain.append(*parsed);
    }

    auto *gs = activeGrantStore();
    if (!gs) {
        return {
            {QStringLiteral("ok"), false},
            {QStringLiteral("action"), action},
            {QStringLiteral("error"), QStringLiteral("grant_store_unavailable")},
        };
    }

    // Strict scope mapping for remote mesh actions (no wildcards).
    QString canonicalScope = QStringLiteral("a2a.intent:") + action;
    QString toolScope;
    if (action == QLatin1String("vault.list"))
        toolScope = QStringLiteral("mcp.tool:bezz_vault_list");
    else if (action == QLatin1String("playlist.link.propose_one_way"))
        toolScope = QStringLiteral("mcp.tool:bezz_playlist_link_create");
    else if (action == QLatin1String("playlist.link.add_items"))
        toolScope = QStringLiteral("mcp.tool:bezz_playlist_link_sync");
    else if (action == QLatin1String("playlist.link.revoke"))
        toolScope = QStringLiteral("mcp.tool:bezz_playlist_link_revoke");

    const OmarchyKit::Crypto::AuthorityGrantV1 &leaf = chain.last();
    QString requiredScope = canonicalScope;
    if (!leaf.scopes.contains(canonicalScope) && !toolScope.isEmpty() && leaf.scopes.contains(toolScope))
        requiredScope = toolScope;

    // Enforce audience isolation: only grants targeted at Rocks/Bezz are accepted.
    const auto *signer = activeSigner();
    const QString myDid = (signer && signer->isValid() && !signer->signerDid().isEmpty())
                              ? signer->signerDid()
                              : QStringLiteral("did:omarchy:bezz:curator");
    const QString leafAud = leaf.audience.trimmed();
    const bool audienceAllowed = (leafAud == m_identity.appId
                                  || leafAud == QStringLiteral("omarchy-rocks:bezz")
                                  || leafAud == QStringLiteral("bezz")
                                  || leafAud == myDid);
    if (!audienceAllowed) {
        return {
            {QStringLiteral("ok"), false},
            {QStringLiteral("action"), action},
            {QStringLiteral("error"), QStringLiteral("audience_mismatch")},
        };
    }

    const qint64 nowMs = QDateTime::currentMSecsSinceEpoch();
    OmarchyKit::Crypto::DelegationVerifyPolicy policy;
    policy.nowMs = nowMs;
    policy.expectedAudience = leafAud;
    policy.requiredScopes = {requiredScope};
    auto refuse = [&action](const QString &reason) -> QJsonObject {
        return {{QStringLiteral("ok"), false}, {QStringLiteral("action"), action}, {QStringLiteral("error"), reason}};
    };
    // Kit 0.4.0 clamps ordinary mesh.send to rung zero. Only an envelope
    // authenticated by mesh.receive has an authoritative sender (rung 2/3).
    const int assurance = envelope.value(QStringLiteral("assurance_rung")).toInt();
    const QString sender = envelope.value(QStringLiteral("sender_did")).toString();
    const QString recipient = envelope.value(QStringLiteral("recipient_did")).toString();
    const QString context = envelope.value(QStringLiteral("context_id")).toString();
    if ((assurance != 2 && assurance != 3) || sender.isEmpty() || sender != leaf.delegate
        || assurance < leaf.coarAssuranceRung)
        return refuse(QStringLiteral("remote_mesh_sender_unverified"));
    if (!signer || !signer->isValid() || recipient != signer->signerDid()
        || recipient.isEmpty() || context != QLatin1String("personal"))
        return refuse(QStringLiteral("remote_mesh_context_mismatch"));

    // Bind the exact request, omitting only credentials and the optional
    // caller echo. The echo can never supply the expected transaction hash.
    QJsonObject request = intent;
    request.remove(QStringLiteral("authority_grant_chain"));
    request.remove(QStringLiteral("handback"));
    request.remove(QStringLiteral("txn_context_hash"));
    if (request.contains(QStringLiteral("_meta"))) {
        auto meta = request.take(QStringLiteral("_meta")).toObject();
        meta.remove(QStringLiteral("authority_grant_chain"));
        if (!meta.isEmpty())
            request.insert(QStringLiteral("_meta"), meta);
    }
    const auto canonical = OmarchyKit::Crypto::JcsCanonicalizer::canonicalize(QJsonObject{
        {QStringLiteral("context_id"), context},
        {QStringLiteral("sender_did"), sender},
        {QStringLiteral("recipient_did"), recipient},
        {QStringLiteral("intent"), request},
    });
    if (!canonical)
        return refuse(QStringLiteral("invalid_transaction_context"));
    policy.expectedTxnContextHash = OmarchyKit::Crypto::sha256Hex(*canonical);
    if (intent.contains(QStringLiteral("txn_context_hash"))
        && intent.value(QStringLiteral("txn_context_hash")).toString() != policy.expectedTxnContextHash)
        return refuse(QStringLiteral("txn_context_hash_mismatch"));

    const auto ver = gs->verifyDelegationChain(chain, buildDelegationKeyResolver(), policy);
    if (!ver.ok) {
        return {
            {QStringLiteral("ok"), false},
            {QStringLiteral("action"), action},
            {QStringLiteral("error"), ver.errorCode.isEmpty() ? QStringLiteral("delegation_chain_denied") : ver.errorCode},
            {QStringLiteral("reason"), ver.reason},
        };
    }
    if (nowMs >= ver.effectiveExpiresAtMs) {
        return {
            {QStringLiteral("ok"), false},
            {QStringLiteral("action"), action},
            {QStringLiteral("error"), QStringLiteral("grant_expired")},
        };
    }

    QString budgetErr;
    int remainingOps = 0;
    if (!gs->consumeGrantBudget(leaf.grantId, nowMs, &budgetErr, &remainingOps)) {
        return {
            {QStringLiteral("ok"), false},
            {QStringLiteral("action"), action},
            {QStringLiteral("error"), budgetErr.isEmpty() ? QStringLiteral("grant_budget_exhausted") : budgetErr},
        };
    }

    if (verifiedOut)
        *verifiedOut = true;
    return {};
}

QJsonObject BezzController::handleA2aVaultIntent(const QJsonObject &intent, bool fromRemoteMesh) {
    return dispatchVaultIntent(intent, fromRemoteMesh, {});
}

QJsonObject BezzController::dispatchVaultIntent(const QJsonObject &intent, bool fromRemoteMesh,
                                               const QJsonObject &envelope) {
    if (intent.value(QStringLiteral("schema")).toString() != QLatin1String("omarchy.a2a-vault-intent/v1")) {
        return {
            {QStringLiteral("ok"), false},
            {QStringLiteral("error"), QStringLiteral("invalid_a2a_vault_intent_schema")},
        };
    }
    if (!m_vault || !m_linkedPlaylists) {
        return {
            {QStringLiteral("ok"), false},
            {QStringLiteral("error"), QStringLiteral("vault_or_linked_playlists_unavailable")},
        };
    }

    const QString action = intent.value(QStringLiteral("action")).toString().trimmed();
    // SECURITY: Remote Thread Mesh peers MUST NEVER remotely trigger local private library dumps,
    // encrypt/upload local private videos to attacker-supplied Vault URLs, revoke local members,
    // or force allow_loopback=true SSRF against localhost services without a cryptographically
    // verified, revocable, budget-bounded AuthorityGrantV1 delegation chain (fails closed otherwise).
    if (fromRemoteMesh) {
        if (action == QLatin1String("vault.list")
            || action == QLatin1String("playlist.link.propose_one_way")
            || action == QLatin1String("playlist.link.add_items")
            || action == QLatin1String("playlist.link.revoke")) {
            if (isPrivacyShieldBlockingEgress()) {
                return {
                    {QStringLiteral("ok"), false},
                    {QStringLiteral("action"), action},
                    {QStringLiteral("error"), QStringLiteral("privacy_shield_egress_blocked")},
                };
            }
            bool chainOk = false;
            const QJsonObject denyObj = verifyRemoteMeshAuthorityGrant(action, intent, envelope, &chainOk);
            if (!chainOk)
                return denyObj;
        }
    }
    const bool allowLoopbackPolicy = !fromRemoteMesh
                                     || qEnvironmentVariableIntValue("OMARCHY_ALLOW_TEST_MESH_LOOPBACK") == 1;
    if (isPrivacyShieldBlockingEgress()) {
        return {
            {QStringLiteral("ok"), false},
            {QStringLiteral("action"), action},
            {QStringLiteral("error"), QStringLiteral("privacy_shield_egress_blocked")},
        };
    }
    const auto *signer = activeSigner();
    const QString myDid = (signer && signer->isValid() && !signer->signerDid().isEmpty())
                              ? signer->signerDid()
                              : QStringLiteral("did:omarchy:bezz:curator");

    auto attachIdentity = [&](QJsonObject &out) {
        out.insert(QStringLiteral("device_kid"), m_linkedPlaylists->localDeviceKid());
        out.insert(QStringLiteral("ed25519_pub_b64"), m_linkedPlaylists->localEd25519PubB64());
        out.insert(QStringLiteral("xwing_pub_b64"), m_linkedPlaylists->localXWingPubB64());
        out.insert(QStringLiteral("signer_did"), myDid);
    };

    if (action == QLatin1String("playlist.link.status")) {
        QJsonObject res = m_linkedPlaylists->playlistStatusForMcp(
            intent.value(QStringLiteral("playlist_id")).toString(
                intent.value(QStringLiteral("playlistId")).toString()));
        res.insert(QStringLiteral("action"), action);
        attachIdentity(res);
        return res;
    }

    if (action == QLatin1String("vault.list")) {
        const int limit = intent.contains(QStringLiteral("limit")) ? intent.value(QStringLiteral("limit")).toInt(25) : 25;
        QJsonObject res = m_vault->queryVideosForMcp(
            intent.value(QStringLiteral("filterMode")).toString(),
            intent.value(QStringLiteral("project")).toString(),
            intent.value(QStringLiteral("query")).toString(),
            limit);
        res.insert(QStringLiteral("action"), action);
        attachIdentity(res);
        return res;
    }

    if (action == QLatin1String("playlist.link.propose_one_way")) {
        const QString title = intent.value(QStringLiteral("title")).toString().trimmed();
        const QString cubiDomain = intent.value(QStringLiteral("cubi_domain")).toString(
            intent.value(QStringLiteral("cubiDomain")).toString());
        const QString domainId = intent.value(QStringLiteral("domain_id")).toString(
            intent.value(QStringLiteral("cubiDomainId")).toString(QStringLiteral("dom_local_sync")));
        const QString syncMode = intent.value(QStringLiteral("sync_mode")).toString(
            intent.value(QStringLiteral("syncMode")).toString(QStringLiteral("single_owner")));
        const QString playlistIdOverride = intent.value(QStringLiteral("playlist_id")).toString(
            intent.value(QStringLiteral("playlistId")).toString()).trimmed();

        QJsonArray viewers = intent.value(QStringLiteral("viewer_members")).toArray();
        if (viewers.isEmpty())
            viewers = intent.value(QStringLiteral("viewers")).toArray();
        const QString singleViewerKid = intent.value(QStringLiteral("viewer_kid")).toString().trimmed();
        if (!singleViewerKid.isEmpty()) {
            viewers.append(QJsonObject{
                {QStringLiteral("kid"), singleViewerKid},
                {QStringLiteral("ed25519_pub_b64"), intent.value(QStringLiteral("viewer_ed25519_pub_b64")).toString().trimmed()},
                {QStringLiteral("xwing_pub_b64"), intent.value(QStringLiteral("viewer_xwing_pub_b64")).toString().trimmed()},
                {QStringLiteral("display_name"), intent.value(QStringLiteral("viewer_display_name")).toString(singleViewerKid)},
            });
        }

        const QVariantMap createRes = m_linkedPlaylists->createOneWayPlaylistWithMembers(
            title, cubiDomain, domainId, viewers, syncMode, playlistIdOverride);
        if (!createRes.value(QStringLiteral("ok")).toBool()) {
            QJsonObject errObj = QJsonObject::fromVariantMap(createRes);
            errObj.insert(QStringLiteral("action"), action);
            return errObj;
        }

        const QString pid = createRes.value(QStringLiteral("playlistId")).toString();
        QStringList itemRefs;
        const QJsonArray itemsArr = intent.contains(QStringLiteral("items"))
                                        ? intent.value(QStringLiteral("items")).toArray()
                                        : intent.value(QStringLiteral("refs")).toArray();
        for (const QJsonValue &iv : itemsArr) {
            if (iv.isString()) {
                const QString s = iv.toString().trimmed();
                if (!s.isEmpty())
                    itemRefs.append(s);
            } else if (iv.isObject()) {
                const QJsonObject io = iv.toObject();
                const QString ref = io.value(QStringLiteral("content_ref")).toString(
                    io.value(QStringLiteral("sha256")).toString()).trimmed();
                if (!ref.isEmpty())
                    itemRefs.append(ref);
            }
        }

        const QString vaultUrl = intent.value(QStringLiteral("vault_url")).toString(
            intent.value(QStringLiteral("vaultUrl")).toString());
        const QString vaultScope = intent.value(QStringLiteral("vault_scope")).toString(
            intent.value(QStringLiteral("vaultScope")).toString());
        const bool allowLoopback = allowLoopbackPolicy
                                   && intent.value(QStringLiteral("allow_loopback")).toBool(
                                       intent.value(QStringLiteral("allowLoopback")).toBool(false));

        QJsonObject out = QJsonObject::fromVariantMap(createRes);
        out.insert(QStringLiteral("action"), action);
        if (!itemRefs.isEmpty()) {
            const QVariantMap addRes = m_linkedPlaylists->addVaultItemsToPlaylist(
                pid, itemRefs, vaultUrl, vaultScope, allowLoopback);
            if (!addRes.value(QStringLiteral("ok")).toBool()) {
                QJsonObject errObj = QJsonObject::fromVariantMap(addRes);
                errObj.insert(QStringLiteral("action"), action);
                errObj.insert(QStringLiteral("playlistId"), pid);
                return errObj;
            }
            out = QJsonObject::fromVariantMap(addRes);
            out.insert(QStringLiteral("action"), action);
        }

        out.remove(QStringLiteral("signedManifest"));
        out.insert(QStringLiteral("playlist_id"), pid);
        out.insert(QStringLiteral("smart_channel_id"), QStringLiteral("smart-linked-") + pid);
        out.insert(QStringLiteral("author_kid"), m_linkedPlaylists->localDeviceKid());
        out.insert(QStringLiteral("author_ed25519_pub_b64"), m_linkedPlaylists->localEd25519PubB64());
        out.insert(QStringLiteral("signed_manifest"), m_linkedPlaylists->signedManifestEnvelopeFor(pid));
        QString bundleId;
        QString grantUrl;
        if (!vaultUrl.trimmed().isEmpty()) {
            const QString recipientPub = intent.value(QStringLiteral("viewer_xwing_pub_b64")).toString().trimmed();
            QString pubErr;
            const QJsonObject ptr = m_linkedPlaylists->publishSignedManifestToVault(
                pid, recipientPub, vaultUrl, vaultScope, allowLoopback, &pubErr);
            if (ptr.isEmpty()) {
                return {
                    {QStringLiteral("ok"), false},
                    {QStringLiteral("action"), action},
                    {QStringLiteral("playlist_id"), pid},
                    {QStringLiteral("error"), pubErr.isEmpty() ? QStringLiteral("manifest_publish_failed") : pubErr},
                };
            }
            bundleId = ptr.value(QStringLiteral("bundle_id")).toString();
            grantUrl = ptr.value(QStringLiteral("grant_url")).toString();
            out.insert(QStringLiteral("manifest_pointer"), ptr);
        }
        out.insert(QStringLiteral("ping"), m_linkedPlaylists->buildPingFor(pid, bundleId, grantUrl));
        return out;
    }

    if (action == QLatin1String("playlist.link.add_items")) {
        const QString pid = intent.value(QStringLiteral("playlist_id")).toString(
            intent.value(QStringLiteral("playlistId")).toString()).trimmed();
        QStringList itemRefs;
        const QJsonArray itemsArr = intent.contains(QStringLiteral("items"))
                                        ? intent.value(QStringLiteral("items")).toArray()
                                        : intent.value(QStringLiteral("refs")).toArray();
        for (const QJsonValue &iv : itemsArr) {
            const QString s = iv.isString() ? iv.toString().trimmed()
                                            : iv.toObject().value(QStringLiteral("content_ref")).toString(
                                                  iv.toObject().value(QStringLiteral("sha256")).toString()).trimmed();
            if (!s.isEmpty())
                itemRefs.append(s);
        }
        const QString vaultUrl = intent.value(QStringLiteral("vault_url")).toString(
            intent.value(QStringLiteral("vaultUrl")).toString());
        const QString vaultScope = intent.value(QStringLiteral("vault_scope")).toString(
            intent.value(QStringLiteral("vaultScope")).toString());
        const bool allowLoopback = allowLoopbackPolicy
                                   && intent.value(QStringLiteral("allow_loopback")).toBool(
                                       intent.value(QStringLiteral("allowLoopback")).toBool(false));
        const QVariantMap addRes = m_linkedPlaylists->addVaultItemsToPlaylist(
            pid, itemRefs, vaultUrl, vaultScope, allowLoopback);
        QJsonObject out = QJsonObject::fromVariantMap(addRes);
        out.insert(QStringLiteral("action"), action);
        out.insert(QStringLiteral("playlist_id"), pid);
        if (addRes.value(QStringLiteral("ok")).toBool()) {
            out.insert(QStringLiteral("author_kid"), m_linkedPlaylists->localDeviceKid());
            out.insert(QStringLiteral("author_ed25519_pub_b64"), m_linkedPlaylists->localEd25519PubB64());
            out.insert(QStringLiteral("signed_manifest"), m_linkedPlaylists->signedManifestEnvelopeFor(pid));
            QString bundleId;
            QString grantUrl;
            if (!vaultUrl.trimmed().isEmpty()) {
                const QString recipientPub = intent.value(QStringLiteral("viewer_xwing_pub_b64")).toString().trimmed();
                QString pubErr;
                const QJsonObject ptr = m_linkedPlaylists->publishSignedManifestToVault(
                    pid, recipientPub, vaultUrl, vaultScope, allowLoopback, &pubErr);
                if (ptr.isEmpty()) {
                    return {
                        {QStringLiteral("ok"), false},
                        {QStringLiteral("action"), action},
                        {QStringLiteral("playlist_id"), pid},
                        {QStringLiteral("error"), pubErr.isEmpty() ? QStringLiteral("manifest_publish_failed") : pubErr},
                    };
                }
                bundleId = ptr.value(QStringLiteral("bundle_id")).toString();
                grantUrl = ptr.value(QStringLiteral("grant_url")).toString();
                out.insert(QStringLiteral("manifest_pointer"), ptr);
            }
            out.insert(QStringLiteral("ping"), m_linkedPlaylists->buildPingFor(pid, bundleId, grantUrl));
        }
        return out;
    }

    if (action == QLatin1String("playlist.link.accept")
        || action == QLatin1String("playlist.link.sync")
        || action == QLatin1String("playlist.link.ping")) {
        const QJsonObject signedEnvelope = intent.value(QStringLiteral("signed_manifest")).toObject();
        const QJsonObject manifestPointer = intent.value(QStringLiteral("manifest_pointer")).toObject();
        const QString vaultUrl = intent.value(QStringLiteral("vault_url")).toString(
            intent.value(QStringLiteral("vaultUrl")).toString());
        const QString vaultScope = intent.value(QStringLiteral("vault_scope")).toString(
            intent.value(QStringLiteral("vaultScope")).toString());
        const bool allowLoopback = allowLoopbackPolicy
                                   && intent.value(QStringLiteral("allow_loopback")).toBool(
                                       intent.value(QStringLiteral("allowLoopback")).toBool(false));
        const bool pullBlobsNow = !fromRemoteMesh && intent.value(QStringLiteral("pull_blobs")).toBool(true);
        const QString pinnedAuthorPub = intent.value(QStringLiteral("author_ed25519_pub_b64")).toString(
            intent.value(QStringLiteral("pinnedAuthorPubB64")).toString()).trimmed();

        QVariantMap resMap;
        if (!signedEnvelope.isEmpty()) {
            resMap = m_linkedPlaylists->acceptOrSyncSignedManifest(
                signedEnvelope, pinnedAuthorPub, vaultUrl, vaultScope, allowLoopback, pullBlobsNow);
        } else if (!manifestPointer.isEmpty()) {
            resMap = m_linkedPlaylists->pullAndAcceptManifestPointer(
                manifestPointer, pinnedAuthorPub, vaultUrl, vaultScope, allowLoopback, pullBlobsNow);
        } else {
            const QString pid = intent.value(QStringLiteral("playlist_id")).toString(
                intent.value(QStringLiteral("playlistId")).toString()).trimmed();
            if (action == QLatin1String("playlist.link.accept")) {
                resMap = m_linkedPlaylists->acceptLinkedPlaylist(
                    pid,
                    intent.value(QStringLiteral("manifest_bundle_id")).toString(
                        intent.value(QStringLiteral("manifestBundleId")).toString(QStringLiteral("vb_pending_sync"))),
                    intent.value(QStringLiteral("domain_id")).toString(
                        intent.value(QStringLiteral("cubiDomainId")).toString()),
                    intent.value(QStringLiteral("grant_url")).toString(
                        intent.value(QStringLiteral("grantUrl")).toString()));
            } else {
                resMap = m_linkedPlaylists->syncLinkedPlaylist(pid);
            }
        }
        QJsonObject out = QJsonObject::fromVariantMap(resMap);
        out.insert(QStringLiteral("action"), action);
        const QString pid = out.value(QStringLiteral("playlistId")).toString(
            intent.value(QStringLiteral("playlist_id")).toString()).trimmed();
        if (!pid.isEmpty()) {
            out.insert(QStringLiteral("playlist_id"), pid);
            out.insert(QStringLiteral("smart_channel_id"), QStringLiteral("smart-linked-") + pid);
        }
        return out;
    }

    if (action == QLatin1String("playlist.link.revoke")) {
        const QString pid = intent.value(QStringLiteral("playlist_id")).toString(
            intent.value(QStringLiteral("playlistId")).toString()).trimmed();
        const QString memberKid = intent.value(QStringLiteral("member_kid")).toString(
            intent.value(QStringLiteral("memberKid")).toString()).trimmed();
        const QString vaultUrl = intent.value(QStringLiteral("vault_url")).toString(
            intent.value(QStringLiteral("vaultUrl")).toString());
        const QString vaultScope = intent.value(QStringLiteral("vault_scope")).toString(
            intent.value(QStringLiteral("vaultScope")).toString());
        const bool allowLoopback = allowLoopbackPolicy
                                   && intent.value(QStringLiteral("allow_loopback")).toBool(
                                       intent.value(QStringLiteral("allowLoopback")).toBool(false));
        const QVariantMap resMap = m_linkedPlaylists->revokeMember(pid, memberKid);
        QJsonObject out = QJsonObject::fromVariantMap(resMap);
        out.insert(QStringLiteral("action"), action);
        out.insert(QStringLiteral("playlist_id"), pid);
        if (resMap.value(QStringLiteral("ok")).toBool()) {
            out.insert(QStringLiteral("author_kid"), m_linkedPlaylists->localDeviceKid());
            out.insert(QStringLiteral("author_ed25519_pub_b64"), m_linkedPlaylists->localEd25519PubB64());
            out.insert(QStringLiteral("signed_manifest"), m_linkedPlaylists->signedManifestEnvelopeFor(pid));
            if (!vaultUrl.trimmed().isEmpty()) {
                QString pubErr;
                const QJsonObject ptr = m_linkedPlaylists->publishSignedManifestToVault(
                    pid, {}, vaultUrl, vaultScope, allowLoopback, &pubErr);
                if (!ptr.isEmpty())
                    out.insert(QStringLiteral("manifest_pointer"), ptr);
            }
        }
        return out;
    }

    if (action == QLatin1String("playlist.link.stream_item")) {
        const QString pid = intent.value(QStringLiteral("playlist_id")).toString(
            intent.value(QStringLiteral("playlistId")).toString()).trimmed();
        const QString iid = intent.value(QStringLiteral("item_id")).toString(
            intent.value(QStringLiteral("itemId")).toString()).trimmed();
        const QString vaultUrl = intent.value(QStringLiteral("vault_url")).toString(
            intent.value(QStringLiteral("vaultUrl")).toString());
        const QString vaultScope = intent.value(QStringLiteral("vault_scope")).toString(
            intent.value(QStringLiteral("vaultScope")).toString());
        const bool allowLoopback = allowLoopbackPolicy
                                   && intent.value(QStringLiteral("allow_loopback")).toBool(
                                       intent.value(QStringLiteral("allowLoopback")).toBool(false));
        const QVariantMap resMap = m_linkedPlaylists->streamItemViaVaultProxy(
            pid, iid, vaultUrl, vaultScope, allowLoopback);
        QJsonObject out = QJsonObject::fromVariantMap(resMap);
        out.insert(QStringLiteral("action"), action);
        if (!pid.isEmpty())
            out.insert(QStringLiteral("playlist_id"), pid);
        if (!iid.isEmpty())
            out.insert(QStringLiteral("item_id"), iid);
        return out;
    }

    return {
        {QStringLiteral("ok"), false},
        {QStringLiteral("action"), action},
        {QStringLiteral("error"), QStringLiteral("unsupported_a2a_vault_intent_action")},
    };
}

int BezzController::processMeshVaultInbox() {
    if (m_meshSocketPath.isEmpty() || !m_linkedPlaylists || !m_vault || isPrivacyShieldBlockingEgress())
        return 0;

    OmarchyKit::AgentMesh::MeshClient client(m_meshSocketPath);
    QString err;
    const QJsonObject pollResp = client.meshPoll(
        QJsonObject{
            {QStringLiteral("only_pending"), true},
            {QStringLiteral("limit"), 50},
        },
        400,
        &err);
    if (pollResp.contains(QStringLiteral("error")))
        return 0;

    const QJsonArray messages = pollResp.value(QStringLiteral("result")).toObject().value(QStringLiteral("messages")).toArray();
    if (messages.isEmpty())
        return 0;

    const auto *signer = activeSigner();
    const QString myDid = (signer && signer->isValid() && !signer->signerDid().isEmpty())
                              ? signer->signerDid()
                              : QStringLiteral("did:omarchy:bezz:curator");
    int processed = 0;

    for (const QJsonValue &mv : messages) {
        const QJsonObject msg = mv.toObject();
        const QString msgId = msg.value(QStringLiteral("message_id")).toString().trimmed();
        if (msgId.isEmpty())
            continue;

        const QString senderDid = msg.value(QStringLiteral("sender_did")).toString().trimmed();
        if (!senderDid.isEmpty() && senderDid == myDid)
            continue;

        const QString recipientDid = msg.value(QStringLiteral("recipient_did")).toString().trimmed();
        if (!recipientDid.isEmpty()
            && recipientDid != myDid
            && recipientDid != QLatin1String("bezz")
            && recipientDid != QLatin1String("did:omarchy:bezz:curator")
            && recipientDid != QLatin1String("*")
            && recipientDid != m_linkedPlaylists->localDeviceKid()) {
            continue;
        }

        const QJsonObject payload = msg.value(QStringLiteral("payload")).toObject();
        const QString topic = payload.value(QStringLiteral("topic")).toString().trimmed();
        if (topic == QLatin1String("a2a.vault.reply"))
            continue;

        const QString bodyText = payload.value(QStringLiteral("body")).toString().trimmed();
        if (!bodyText.startsWith(QLatin1Char('{')))
            continue;

        QJsonParseError perr {};
        const QJsonDocument doc = QJsonDocument::fromJson(bodyText.toUtf8(), &perr);
        if (perr.error != QJsonParseError::NoError || !doc.isObject())
            continue;

        const QJsonObject intent = doc.object();
        if (intent.value(QStringLiteral("schema")).toString() != QLatin1String("omarchy.a2a-vault-intent/v1"))
            continue;
        if (intent.value(QStringLiteral("role")).toString() == QLatin1String("reply"))
            continue;

        QJsonObject reply = dispatchVaultIntent(intent, /*fromRemoteMesh=*/true, msg);
        reply.remove(QStringLiteral("signedManifest"));
        reply.insert(QStringLiteral("schema"), QStringLiteral("omarchy.a2a-vault-intent/v1"));
        reply.insert(QStringLiteral("role"), QStringLiteral("reply"));
        reply.insert(QStringLiteral("in_reply_to"), msgId);
        if (intent.contains(QStringLiteral("request_id")))
            reply.insert(QStringLiteral("request_id"), intent.value(QStringLiteral("request_id")));

        if (reply.contains(QStringLiteral("manifest_pointer"))
            && QJsonDocument(reply).toJson(QJsonDocument::Compact).size() > 3600) {
            reply.remove(QStringLiteral("signed_manifest"));
            if (QJsonDocument(reply).toJson(QJsonDocument::Compact).size() > 3800)
                reply.remove(QStringLiteral("ping"));
        }

        const QString threadId = msg.value(QStringLiteral("thread_id")).toString().trimmed();
        const QString ctxId = msg.value(QStringLiteral("context_id")).toString(QStringLiteral("personal")).trimmed();

        QJsonObject sendParams{
            {QStringLiteral("sender_did"), myDid},
            {QStringLiteral("recipient_did"), senderDid.isEmpty() ? myDid : senderDid},
            {QStringLiteral("context_id"), ctxId.isEmpty() ? QStringLiteral("personal") : ctxId},
            {QStringLiteral("kind"), QStringLiteral("message")},
            {QStringLiteral("payload"),
             QJsonObject{
                 {QStringLiteral("topic"), QStringLiteral("a2a.vault.reply")},
                 {QStringLiteral("subject"), QStringLiteral("bezz:a2a-vault-reply")},
                 {QStringLiteral("body"), QString::fromUtf8(QJsonDocument(reply).toJson(QJsonDocument::Compact))},
             }},
        };
        if (!threadId.isEmpty())
            sendParams.insert(QStringLiteral("thread_id"), threadId);

        (void)client.meshSend(sendParams, 500, &err);
        (void)client.call(QStringLiteral("mesh.ack"), QJsonObject{{QStringLiteral("message_id"), msgId}}, 400, &err);
        ++processed;
    }

    return processed;
}
