#include "daemon/rocks_daemon.h"

#include "agent/bezz_controller.h"
#include "agent/mcp_loopback.h"
#include "omarchy_kit/agent_mesh/mesh_client.hpp"
#include "omarchy_kit/core/fs_util.hpp"
#include "omarchy_kit/core/posix_listen_fds.hpp"
#include "omarchy_kit/crypto/pqc_primitives.hpp"

#include <QDateTime>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QJsonDocument>
#include <QMetaObject>
#include <QPointer>
#include <QRegularExpression>
#include <QTimer>

#include <cerrno>
#include <cstring>
#include <fcntl.h>
#include <openssl/crypto.h>
#include <stop_token>
#include <sys/file.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <unistd.h>

namespace omarchy::daemon {

namespace {

using namespace OmarchyKit::AgentMesh;
using namespace OmarchyKit::Core;
using namespace OmarchyKit::Crypto;

// The UI directly executes these two legacy destructive actions. Every
// other MCP challenge returns its result through the original caller.
bool requiresMcpRetry(const QString &tool) {
    return tool != QLatin1String("bezz_remove_channel") && tool != QLatin1String("bezz_merge_playlists");
}

bool requiresHttpSession(const QString &tool) {
    static const QSet<QString> tools{
        QStringLiteral("bezz_publish_playlist"), QStringLiteral("bezz_vault_send"),
        QStringLiteral("bezz_vault_pull"), QStringLiteral("bezz_playlist_link_create"),
        QStringLiteral("bezz_playlist_link_accept"), QStringLiteral("bezz_playlist_link_sync"),
        QStringLiteral("bezz_playlist_link_revoke"),
    };
    return tools.contains(tool);
}

QString readHostBootId() {
    QFile f(QStringLiteral("/proc/sys/kernel/random/boot_id"));
    if (f.open(QIODevice::ReadOnly)) {
        const QString id = QString::fromUtf8(f.readAll()).trimmed();
        if (!id.isEmpty())
            return id;
    }
    return QStringLiteral("boot-") + QString::fromLatin1(randomBytes(8).toHex());
}

bool isValidHerdrPaneId(const QString &paneId) {
    static const QRegularExpression kPaneRe(QStringLiteral(R"(\A[A-Za-z0-9._:-]{1,64}\z)"));
    return kPaneRe.match(paneId).hasMatch() && !paneId.contains(QStringLiteral(".."));
}

bool isVerifiedOwnerSocket(const QString &path) {
    if (path.isEmpty() || path.contains(QStringLiteral("..")) || !QDir::isAbsolutePath(path))
        return false;
    struct stat st {};
    const QByteArray raw = QFile::encodeName(path);
    if (::lstat(raw.constData(), &st) != 0)
        return false;
    if (S_ISLNK(st.st_mode) || !S_ISSOCK(st.st_mode))
        return false;
    if (st.st_uid != ::geteuid())
        return false;
    return (st.st_mode & 0077) == 0;
}

bool isSafeStaticSocketPath(const QString &path) {
    return !path.isEmpty() && QDir::isAbsolutePath(path) && !path.contains(QStringLiteral(".."));
}

static constexpr int kMaxLoopbackSockets = 32;
static constexpr qsizetype kMaxHttpHeaderBytes = 16 * 1024;
static constexpr qsizetype kMaxHttpBodyBytes = 1024 * 1024;
static constexpr int kHttpIdleTimeoutMs = 10000;

QString canonicalMcpCancelKey(const QJsonValue &id) {
    if (id.isString()) {
        const QString s = id.toString();
        return s.isEmpty() ? QString() : (QStringLiteral("req:s:") + s);
    }
    if (id.isDouble())
        return QStringLiteral("req:n:") + QString::number(id.toInteger());
    return {};
}

QString scopedMcpCancelKey(const OmarchyKit::AgentMesh::McpRequestContext &ctx, const QJsonValue &id) {
    const QString reqKey = canonicalMcpCancelKey(id);
    if (reqKey.isEmpty())
        return {};
    QString caller = ctx.callerId.trimmed();
    if (caller.isEmpty()) {
        caller = ctx.provenance.verified
                     ? QStringLiteral("pid:%1:%2").arg(ctx.provenance.uid).arg(ctx.provenance.pid)
                     : QStringLiteral("local");
    }
    const QString sid = ctx.sessionId.trimmed();
    const QString conn = ctx.connectionId.trimmed();
    return QStringLiteral("c") + QString::number(caller.size()) + QLatin1Char(':') + caller
        + QStringLiteral("|s") + QString::number(sid.size()) + QLatin1Char(':') + sid
        + QStringLiteral("|k") + QString::number(conn.size()) + QLatin1Char(':') + conn
        + QStringLiteral("|r:") + reqKey;
}

} // namespace

QJsonObject HerdrContext::toJson() const {
    return QJsonObject{
        {QStringLiteral("active"), active},
        {QStringLiteral("pane_id"), paneId},
        {QStringLiteral("socket_path"), socketPath},
        {QStringLiteral("socket_verified"), socketVerified},
    };
}

HerdrContext HerdrContext::detect() {
    HerdrContext ctx;
    const QString rawPane = qEnvironmentVariable("HERDR_PANE_ID").trimmed();
    const QString rawSock = qEnvironmentVariable("HERDR_SOCKET_PATH").trimmed();
    if (!rawPane.isEmpty() && isValidHerdrPaneId(rawPane))
        ctx.paneId = rawPane;
    if (!rawSock.isEmpty() && isSafeStaticSocketPath(rawSock)) {
        ctx.socketPath = QDir::cleanPath(rawSock);
        ctx.socketVerified = isVerifiedOwnerSocket(ctx.socketPath);
    }
    ctx.active = !ctx.paneId.isEmpty() || !ctx.socketPath.isEmpty();
    return ctx;
}

RocksDaemon::RocksDaemon(QObject *parent)
    : QObject(parent),
      m_bootId(readHostBootId()) {}

RocksDaemon::~RocksDaemon() {
    stop();
}

bool RocksDaemon::acquireSingleOwnerLock(QString *errorOut) {
    if (!FsUtil::ensurePrivateDir0700(m_options.runtimeDir, errorOut))
        return false;

    m_lockPath = m_options.runtimeDir + QStringLiteral("/daemon.lock");
    const QByteArray lockRaw = QFile::encodeName(m_lockPath);
    const int fd = ::open(lockRaw.constData(), O_CREAT | O_RDWR | O_NOFOLLOW | O_CLOEXEC, 0600);
    if (fd < 0) {
        if (errorOut)
            *errorOut = QStringLiteral("failed to open daemon.lock: %1").arg(QString::fromLocal8Bit(std::strerror(errno)));
        return false;
    }

    struct stat st {};
    if (::fstat(fd, &st) != 0 || !S_ISREG(st.st_mode) || st.st_uid != ::geteuid()) {
        ::close(fd);
        if (errorOut)
            *errorOut = QStringLiteral("invalid daemon.lock ownership or file type");
        return false;
    }
    if ((st.st_mode & 0077) != 0 && ::fchmod(fd, 0600) != 0) {
        ::close(fd);
        if (errorOut)
            *errorOut = QStringLiteral("chmod 0600 failed on daemon.lock");
        return false;
    }
    if (::flock(fd, LOCK_EX | LOCK_NB) != 0) {
        const int err = errno;
        ::close(fd);
        if (errorOut) {
            *errorOut = (err == EWOULDBLOCK || err == EAGAIN)
                            ? QStringLiteral("daemon_already_running")
                            : QStringLiteral("flock daemon.lock failed: %1").arg(QString::fromLocal8Bit(std::strerror(err)));
        }
        return false;
    }

    const QByteArray pidInfo = QStringLiteral("pid=%1\nstarted=%2\n")
                                   .arg(::getpid())
                                   .arg(QDateTime::currentDateTimeUtc().toString(Qt::ISODate))
                                   .toUtf8();
    if (::ftruncate(fd, 0) == 0) {
        const ssize_t written = ::pwrite(fd, pidInfo.constData(), static_cast<size_t>(pidInfo.size()), 0);
        if (written != pidInfo.size()) {
            qWarning("RocksDaemon: failed to write PID metadata to daemon.lock (%s)",
                     written < 0 ? std::strerror(errno) : "short write");
        }
    }

    m_lockFd = fd;
    return true;
}

void RocksDaemon::releaseSingleOwnerLock() {
    if (m_lockFd >= 0) {
        (void)::flock(m_lockFd, LOCK_UN);
        ::close(m_lockFd);
        m_lockFd = -1;
    }
    // Intentionally never unlink daemon.lock inside 0700 runtimeDir to prevent
    // concurrent two-inode flock() races between overlapping daemon startups.
    m_lockPath.clear();
}

bool RocksDaemon::start(const RocksDaemonOptions &options, QString *errorOut) {
    stop();

    m_options = options;
    if (m_options.runtimeDir.trimmed().isEmpty())
        m_options.runtimeDir = FsUtil::xdgRuntimeDir(m_identity.appId);
    if (m_options.stateDir.trimmed().isEmpty())
        m_options.stateDir = FsUtil::xdgStateDir(m_identity.appId);
    if (m_options.dataDir.trimmed().isEmpty())
        m_options.dataDir = FsUtil::xdgDataDir(m_identity.appId);
    if (m_options.configDir.trimmed().isEmpty())
        m_options.configDir = FsUtil::xdgConfigDir(m_identity.configFolder);
    if (m_options.agentsDir.trimmed().isEmpty())
        m_options.agentsDir = AgentsDirProjection::defaultAgentsDir();
    if (m_options.identityDir.trimmed().isEmpty())
        m_options.identityDir = m_options.dataDir + QStringLiteral("/identity");
    if (m_options.meshSocketPath.trimmed().isEmpty())
        m_options.meshSocketPath = MeshClient::resolveSocketPath();
    if (m_options.lockDir.trimmed().isEmpty())
        m_options.lockDir = PrivacyShieldLock::defaultLockDir();
    if (m_options.activeContextId.trimmed().isEmpty())
        m_options.activeContextId = QStringLiteral("personal");
    if (!m_options.extraTrustedUiBinaries.contains(m_identity.appId))
        m_options.extraTrustedUiBinaries << m_identity.appId;

    m_options.runtimeDir = QDir::cleanPath(m_options.runtimeDir);
    if (!acquireSingleOwnerLock(errorOut))
        return false;

    SqliteStoreOpenOptions dbOpts;
    dbOpts.dbPath = m_options.stateDir + QStringLiteral("/daemon.db");
    dbOpts.contextId = m_options.activeContextId;
    dbOpts.privacyTier = PrivacyTier::Standard;
    dbOpts.encryptionKeyHex = m_options.encryptionKeyHex;
    if (dbOpts.encryptionKeyHex.trimmed().isEmpty() && dbOpts.dbPath.trimmed() != QLatin1String(":memory:")) {
        QString keyErr;
        const QString provisioned = SqliteStore::loadOrProvisionKeyHex(
            dbOpts.dbPath,
            QStringLiteral("omarchy-rocks-daemon-db-key"),
            QStringLiteral("OMARCHY_ROCKS_DAEMON_DB_KEY"),
            &keyErr);
        if (provisioned.isEmpty()) {
            if (errorOut)
                *errorOut = keyErr.isEmpty() ? QStringLiteral("Failed to load or provision daemon.db SQLCipher key") : keyErr;
            stop();
            return false;
        }
        dbOpts.encryptionKeyHex = provisioned;
    }
    dbOpts.hlcNodeId = QStringLiteral("omarchy-rocks-daemon");
    const SqliteOpenResult openRes = m_store.open(dbOpts);
    if (!m_options.encryptionKeyHex.isEmpty()) {
        OPENSSL_cleanse(m_options.encryptionKeyHex.data(), static_cast<size_t>(m_options.encryptionKeyHex.size()) * sizeof(QChar));
        m_options.encryptionKeyHex.clear();
    }
    if (!dbOpts.encryptionKeyHex.isEmpty()) {
        OPENSSL_cleanse(dbOpts.encryptionKeyHex.data(), static_cast<size_t>(dbOpts.encryptionKeyHex.size()) * sizeof(QChar));
        dbOpts.encryptionKeyHex.clear();
    }
    if (!openRes.ok) {
        if (errorOut)
            *errorOut = openRes.errorCode + QStringLiteral(": ") + openRes.message;
        stop();
        return false;
    }

    m_deviceIdentity = std::make_unique<OmarchyKit::Crypto::DeviceIdentity>(m_options.identityDir, m_options.enableMldsa65);
    if (!m_deviceIdentity->isValid()) {
        if (errorOut)
            *errorOut = QStringLiteral("Failed to initialize DeviceIdentity");
        stop();
        return false;
    }
    const QString did = QStringLiteral("did:omarchy:rocks:") + m_deviceIdentity->ed25519FingerprintSha256().left(16);
    m_signer = std::make_unique<ReceiptSigner>(
        m_deviceIdentity->makeReceiptSigner(did, QStringLiteral("omarchy:rocks")));

    m_grantStore = std::make_unique<RuntimeGrantStore>(&m_store);
    m_admissionStore = std::make_unique<PeerAdmissionPolicyStore>(&m_store);
    m_actionGate = std::make_unique<ActionGate>(&m_store, m_signer.get());
    m_mcpServer = std::make_unique<McpServer>(m_identity.toKitIdentity(), &m_store, m_actionGate.get(), this);
    m_mcpServer->setRuntimeGrantStore(m_grantStore.get());
    {
        const QString localDid = m_signer->signerDid();
        const QString localEdPub = m_signer->ed25519PubkeyB64();
        const QByteArray localMlDsaPub = m_deviceIdentity->mlDsa65PublicKeyPem();
        m_mcpServer->setDelegationKeyResolver(
            [localDid, localEdPub, localMlDsaPub](const QString &delegatorDid) -> OmarchyKit::Crypto::PinnedSignerKey {
                OmarchyKit::Crypto::PinnedSignerKey key;
                if (!localDid.isEmpty() && delegatorDid == localDid) {
                    key.found = true;
                    key.ed25519PubkeyB64 = localEdPub;
                    key.mlDsa65PubPem = localMlDsaPub;
                }
                return key;
            },
            QStringLiteral("omarchy-rocks"));
    }

    m_acpSocketPath = m_options.runtimeDir + QStringLiteral("/acp.sock");
    m_mcpSocketPath = m_options.runtimeDir + QStringLiteral("/mcp.sock");
    m_controlSocketPath = m_options.runtimeDir + QStringLiteral("/control.sock");

    const ListenFdsResult listenFds = PosixListenFds::parseFromEnvironment(/*unsetEnvironment=*/true);
    int acpFd = -1;
    int mcpFd = -1;
    int ctlFd = -1;
    if (listenFds.activated) {
        if (!listenFds.valid) {
            if (errorOut)
                *errorOut = listenFds.error.isEmpty() ? QStringLiteral("invalid LISTEN_FDS environment") : listenFds.error;
            stop();
            return false;
        }
        acpFd = listenFds.findFdByName(QStringLiteral("acp"));
        mcpFd = listenFds.findFdByName(QStringLiteral("mcp"));
        ctlFd = listenFds.findFdByName(QStringLiteral("control"));
        if (acpFd < 0 && mcpFd < 0 && ctlFd < 0 && listenFds.fds.size() >= 3) {
            acpFd = listenFds.fds.at(0).fd;
            mcpFd = listenFds.fds.at(1).fd;
            ctlFd = listenFds.fds.at(2).fd;
        }
    }

    if (!startAcpServer(acpFd, errorOut)) {
        stop();
        return false;
    }

    m_mcpRpcServer = std::make_unique<UnixJsonRpcServer>(kDefaultMaxJsonRpcFrameBytes, this);
    m_mcpRpcServer->setExtraTrustedUiBinaries(m_options.extraTrustedUiBinaries);
    m_mcpRpcServer->setAsyncRequestHandler(
        [this](const QString &method,
               const QJsonObject &params,
               const QJsonValue &id,
               const PeerProvenance &peer,
               quint64 connectionId,
               RpcResponder responder) {
            QJsonObject req{
                {QStringLiteral("jsonrpc"), QStringLiteral("2.0")},
                {QStringLiteral("method"), method},
                {QStringLiteral("params"), params},
            };
            if (!id.isUndefined() && !id.isNull())
                req.insert(QStringLiteral("id"), id);
            if (method == QLatin1String("grants.verify")) {
                (void)responder.sendReply(handleGrantsVerify(id, params));
                return;
            }
            auto sharedResponder = std::make_shared<RpcResponder>(std::move(responder));
            dispatchMcpRpcAsync(
                req,
                peer,
                [sharedResponder](const QJsonObject &resp) {
                    if (sharedResponder)
                        (void)sharedResponder->sendReply(resp);
                },
                [sharedResponder](const QString &notifyMethod, const QJsonObject &notifyParams) {
                    if (sharedResponder)
                        (void)sharedResponder->sendNotification(notifyMethod, notifyParams);
                },
                {},
                {},
                QStringLiteral("unix:%1").arg(connectionId),
                sharedResponder->stopToken());
        });

    bool mcpListenOk = (mcpFd >= 0)
                           ? m_mcpRpcServer->listenSocketDescriptor(mcpFd, errorOut)
                           : m_mcpRpcServer->listen(m_mcpSocketPath, errorOut);
    if (!mcpListenOk) {
        stop();
        return false;
    }

    m_controlRpcServer = std::make_unique<UnixJsonRpcServer>(kDefaultMaxJsonRpcFrameBytes, this);
    m_controlRpcServer->setExtraTrustedUiBinaries(m_options.extraTrustedUiBinaries);
    m_controlRpcServer->setRequestHandler(
        [this](const QString &method, const QJsonValue &params, const QJsonValue &id, const PeerProvenance &peer) {
            return dispatchControlRpc(method, params, id, peer);
        });

    bool ctlListenOk = (ctlFd >= 0)
                           ? m_controlRpcServer->listenSocketDescriptor(ctlFd, errorOut)
                           : m_controlRpcServer->listen(m_controlSocketPath, errorOut);
    if (!ctlListenOk) {
        stop();
        return false;
    }

    // Bind single-owner HTTP loopback ONLY if explicitly opted in via environment variable.
    if (m_options.startLoopbackHttp && m_identity.readEnv(QStringLiteral("ENABLE_LOOPBACK_TCP")) == QLatin1String("1"))
        (void)startLoopbackHttpIfOptedIn();

    (void)writeBezzAgentManifest();

    m_running = true;
    return true;
}

void RocksDaemon::stop() {
    m_running = false;
    stopLoopbackHttp();

    if (m_adoptedAcpNotifier) {
        m_adoptedAcpNotifier->setEnabled(false);
        m_adoptedAcpNotifier.reset();
    }
    if (m_adoptedAcpFd >= 0) {
        ::close(m_adoptedAcpFd);
        m_adoptedAcpFd = -1;
    }

    for (auto &kv : m_acpClients) {
        if (kv.second && kv.second->socket) {
            kv.second->socket->disconnect(this);
            kv.second->socket->close();
            kv.second->socket->deleteLater();
        }
    }
    m_acpClients.clear();
    if (m_acpLocalServer) {
        if (m_acpLocalServer->isListening())
            m_acpLocalServer->close();
        m_acpLocalServer->deleteLater();
        m_acpLocalServer = nullptr;
    }
    if (m_ownsAcpSocketFile && !m_acpSocketPath.isEmpty()) {
        (void)QLocalServer::removeServer(m_acpSocketPath);
        if (QFile::exists(m_acpSocketPath))
            (void)::unlink(QFile::encodeName(m_acpSocketPath).constData());
    }
    m_ownsAcpSocketFile = false;

    if (m_mcpRpcServer) {
        m_mcpRpcServer->stop();
        m_mcpRpcServer.reset();
    }
    if (m_controlRpcServer) {
        m_controlRpcServer->stop();
        m_controlRpcServer.reset();
    }
    if (m_mcpServer) {
        m_mcpServer->stopLoopbackHttp();
        m_mcpServer.reset();
    }
    m_pendingGates.clear();
    m_approvedMcpRetries.clear();
    m_pendingElicitations.clear();
    {
        std::lock_guard<std::mutex> lock(m_sessionOwnersMutex);
        m_mcpSessionOwners.clear();
        m_terminatedMcpSessions.clear();
    }
    m_actionGate.reset();
    m_admissionStore.reset();
    m_grantStore.reset();
    m_signer.reset();
    m_deviceIdentity.reset();
    m_store.close();
    releaseSingleOwnerLock();
}

bool RocksDaemon::startAcpServer(int activatedFd, QString *errorOut) {
    if (activatedFd >= 0) {
        // Adopt systemd LISTEN_FDS directly with QSocketNotifier + accept4:
        // QLocalServer::listen(qintptr) + close() would unlink systemd's acp.sock on stop().
        const int fl = ::fcntl(activatedFd, F_GETFL, 0);
        if (fl < 0 || ::fcntl(activatedFd, F_SETFL, fl | O_NONBLOCK) != 0) {
            if (errorOut)
                *errorOut = QStringLiteral("failed to set O_NONBLOCK on activated ACP socket");
            return false;
        }
        const int fdFlags = ::fcntl(activatedFd, F_GETFD, 0);
        if (fdFlags >= 0)
            (void)::fcntl(activatedFd, F_SETFD, fdFlags | FD_CLOEXEC);

        m_adoptedAcpFd = activatedFd;
        m_ownsAcpSocketFile = false;
        m_adoptedAcpNotifier = std::make_unique<QSocketNotifier>(m_adoptedAcpFd, QSocketNotifier::Read, this);
        connect(m_adoptedAcpNotifier.get(), &QSocketNotifier::activated, this, &RocksDaemon::onAdoptedAcpAcceptReady);
        return true;
    }

    m_acpLocalServer = new QLocalServer(this);
    connect(m_acpLocalServer, &QLocalServer::newConnection, this, &RocksDaemon::onNewAcpConnection);

    const QByteArray rawSock = QFile::encodeName(m_acpSocketPath);
    struct stat st {};
    if (::lstat(rawSock.constData(), &st) == 0) {
        if (S_ISLNK(st.st_mode)) {
            if (errorOut)
                *errorOut = QStringLiteral("refusing symlink at ACP socket path: %1").arg(m_acpSocketPath);
            return false;
        }
        (void)QLocalServer::removeServer(m_acpSocketPath);
        if (QFile::exists(m_acpSocketPath))
            (void)::unlink(rawSock.constData());
    }

    m_acpLocalServer->setSocketOptions(QLocalServer::UserAccessOption);
    if (!m_acpLocalServer->listen(m_acpSocketPath)) {
        if (errorOut)
            *errorOut = m_acpLocalServer->errorString();
        return false;
    }
    if (::chmod(rawSock.constData(), 0600) != 0) {
        if (errorOut)
            *errorOut = QStringLiteral("chmod 0600 failed on ACP socket");
        return false;
    }
    m_ownsAcpSocketFile = true;
    return true;
}

void RocksDaemon::onNewAcpConnection() {
    while (m_acpLocalServer && m_acpLocalServer->hasPendingConnections()) {
        QLocalSocket *sock = m_acpLocalServer->nextPendingConnection();
        if (!sock)
            continue;
        attachAcpClientSocket(sock);
    }
}

void RocksDaemon::onAdoptedAcpAcceptReady() {
    if (m_adoptedAcpFd < 0)
        return;
    for (;;) {
        const int clientFd = ::accept4(m_adoptedAcpFd, nullptr, nullptr, SOCK_NONBLOCK | SOCK_CLOEXEC);
        if (clientFd < 0) {
            if (errno == EINTR)
                continue;
            break;
        }
        auto *sock = new QLocalSocket(this);
        if (!sock->setSocketDescriptor(clientFd, QLocalSocket::ConnectedState, QIODevice::ReadWrite)) {
            sock->deleteLater();
            ::close(clientFd);
            continue;
        }
        attachAcpClientSocket(sock);
    }
}

void RocksDaemon::attachAcpClientSocket(QLocalSocket *sock) {
    if (!sock)
        return;
    const PeerProvenance prov = PeerProvenance::inspectUnixPeer(
        static_cast<int>(sock->socketDescriptor()),
        m_options.extraTrustedUiBinaries);
    if (!isAllowedAcpPeer(prov)) {
        sock->abort();
        sock->deleteLater();
        return;
    }

    auto conn = std::make_unique<AcpPeerConn>();
    conn->socket = sock;
    conn->provenance = prov;
    AcpServerInfo info;
    info.name = QStringLiteral("bezz");
    info.title = QStringLiteral("Bezz — Omarchy Rocks Agent");
    info.version = m_identity.version;
    info.supportedModes = {QStringLiteral("observe"), QStringLiteral("codrive"), QStringLiteral("autopilot"), QStringLiteral("default")};
    info.availableModels = {QStringLiteral("curator-local"), QStringLiteral("default")};
    conn->server = std::make_unique<AcpServer>(info);
    conn->server->setOutboundSender([sock](const QJsonObject &obj) {
        if (!sock || sock->state() != QLocalSocket::ConnectedState)
            return;
        sock->write(QJsonDocument(obj).toJson(QJsonDocument::Compact) + '\n');
        sock->flush();
    });
    attachDefaultAcpHandler(conn->server.get(), prov);

    connect(sock, &QLocalSocket::readyRead, this, [this, sock] { onAcpReadyRead(sock); });
    connect(sock, &QLocalSocket::disconnected, this, [this, sock] { onAcpDisconnected(sock); });
    m_acpClients.emplace(sock, std::move(conn));
    if (sock->bytesAvailable() > 0)
        onAcpReadyRead(sock);
}

bool RocksDaemon::isAllowedAcpPeer(const PeerProvenance &peer) {
    return peer.verified
           && peer.uid == ::geteuid()
           && !peer.isSandboxProcess
           && !peer.isBrowserOrigin;
}

void RocksDaemon::attachDefaultAcpHandler(AcpServer *server, const PeerProvenance &peer) {
    if (!server)
        return;
    if (m_acpPromptHandler) {
        server->setPromptHandler([this, peer](
                                     const AcpSessionState &session,
                                     const QJsonArray &promptBlocks,
                                     const AcpServer::ChunkEmitter &emitChunk,
                                     const AcpServer::PermissionRequester &requestPermission,
                                     std::function<void(bool ok, const QString &stopReasonOrError)> finish) {
            if (!isAllowedAcpPeer(peer)) {
                finish(false, QStringLiteral("sandboxed or browser peer denied ACP execution"));
                return;
            }
            m_acpPromptHandler(session, promptBlocks, emitChunk, requestPermission, std::move(finish));
        });
        return;
    }
    server->setPromptHandler([this, peer](
                                 const AcpSessionState &session,
                                 const QJsonArray &promptBlocks,
                                 const AcpServer::ChunkEmitter &emitChunk,
                                 const AcpServer::PermissionRequester &requestPermission,
                                 std::function<void(bool ok, const QString &stopReasonOrError)> finish) {
        (void)requestPermission;
        if (!isAllowedAcpPeer(peer)) {
            finish(false, QStringLiteral("sandboxed or browser peer denied ACP execution"));
            return;
        }
        QString combinedText;
        for (const QJsonValue &blk : promptBlocks) {
            const QJsonObject obj = blk.toObject();
            if (obj.value(QStringLiteral("type")).toString() == QLatin1String("text"))
                combinedText += obj.value(QStringLiteral("text")).toString();
        }
        emitChunk(QStringLiteral("Bezz [%1]: Ready (%2).").arg(session.mode, combinedText.trimmed().left(80)));
        finish(true, QStringLiteral("end_turn"));
    });
}

void RocksDaemon::onAcpReadyRead(QLocalSocket *socket) {
    auto it = m_acpClients.find(socket);
    if (!socket || it == m_acpClients.end() || !it->second)
        return;
    AcpPeerConn &conn = *it->second;
    QByteArray &buf = conn.buffer;

    while (socket->bytesAvailable() > 0 || buf.contains('\n')) {
        if (socket->bytesAvailable() > 0) {
            const qsizetype remaining = (kDefaultMaxJsonRpcFrameBytes + 1) - buf.size();
            if (remaining <= 0) {
                socket->abort();
                return;
            }
            buf.append(socket->read(std::min<qsizetype>(socket->bytesAvailable(), remaining)));
        }
        while (true) {
            const qsizetype nl = buf.indexOf('\n');
            if (nl < 0) {
                if (buf.size() > kDefaultMaxJsonRpcFrameBytes) {
                    socket->abort();
                    return;
                }
                break;
            }
            if (nl > kDefaultMaxJsonRpcFrameBytes) {
                socket->abort();
                return;
            }
            const QByteArray line = buf.left(nl).trimmed();
            buf.remove(0, nl + 1);
            if (!line.isEmpty())
                conn.server->feedLine(line);
        }
    }
}

void RocksDaemon::onAcpDisconnected(QLocalSocket *socket) {
    m_acpClients.erase(socket);
    if (socket)
        socket->deleteLater();
}

void RocksDaemon::setAcpPromptHandler(AcpServer::PromptHandler handler) {
    m_acpPromptHandler = std::move(handler);
    for (auto &kv : m_acpClients) {
        if (kv.second && kv.second->server)
            attachDefaultAcpHandler(kv.second->server.get(), kv.second->provenance);
    }
}

void RocksDaemon::setDeferredToolExecutor(DeferredToolExecutor executor) {
    m_deferredToolExecutor = std::move(executor);
}

void RocksDaemon::setHerdrPeerVerifier(HerdrPeerVerifier verifier) {
    m_herdrPeerVerifier = std::move(verifier);
}

bool RocksDaemon::verifyPeerViaHerdrSocket(
    const QString &herdrSockPath,
    qint64 pid,
    quint64 startTimeTicks,
    const QString &paneId,
    QString *errorOut
) {
    if (!isVerifiedOwnerSocket(herdrSockPath) || pid <= 0 || startTimeTicks == 0 || !isValidHerdrPaneId(paneId)) {
        if (errorOut)
            *errorOut = QStringLiteral("herdr_verification_required");
        return false;
    }

    QString rpcErr;
    const QJsonObject resp = UnixJsonRpcClient::call(
        herdrSockPath,
        QStringLiteral("pane.verify_peer"),
        QJsonObject{
            {QStringLiteral("pid"), static_cast<qint64>(pid)},
            {QStringLiteral("start_time_ticks"), static_cast<qint64>(startTimeTicks)},
            {QStringLiteral("pane_id"), paneId},
        },
        300,
        kDefaultMaxJsonRpcFrameBytes,
        &rpcErr);
    if (!rpcErr.isEmpty() || resp.isEmpty() || resp.contains(QStringLiteral("error"))) {
        if (errorOut)
            *errorOut = QStringLiteral("herdr_pane_mismatch_or_unverified");
        return false;
    }

    const QJsonObject res = resp.contains(QStringLiteral("result")) && resp.value(QStringLiteral("result")).isObject()
                                ? resp.value(QStringLiteral("result")).toObject()
                                : resp;
    const bool verified = res.value(QStringLiteral("verified")).toBool(false);
    const QString reportedPane = res.value(QStringLiteral("pane_id")).toString().trimmed();
    const qint64 reportedPid = res.value(QStringLiteral("pid")).toInteger(-1);
    const qint64 reportedStart = res.value(QStringLiteral("start_time_ticks")).toInteger(-1);
    if (!verified || reportedPane != paneId || (reportedPid > 0 && reportedPid != pid)
        || (reportedStart >= 0 && static_cast<quint64>(reportedStart) != startTimeTicks)) {
        if (errorOut)
            *errorOut = QStringLiteral("herdr_pane_mismatch_or_unverified");
        return false;
    }
    return true;
}

QString RocksDaemon::deriveCallerId(const PeerProvenance &peer, const QString &sessionId) {
    if (peer.verified)
        return QStringLiteral("pid:%1:%2:%3").arg(peer.uid).arg(peer.pid).arg(peer.startTimeTicks);
    if (peer.authChannel == PeerAuthChannel::LoopbackBearerToken) {
        const QString cleanSid = sessionId.trimmed();
        if (!cleanSid.isEmpty())
            return QStringLiteral("session:") + cleanSid;
        return QStringLiteral("http-bearer");
    }
    return QStringLiteral("local");
}

bool RocksDaemon::isCapabilityPermittedByGrant(const QStringList &grantCaps, const QString &toolName,
                                               const HerdrContext &herdr) {
    if (grantCaps.contains(QStringLiteral("*")) || grantCaps.contains(QStringLiteral("mcp:*")))
        return true;
    const QString cleanTool = toolName.trimmed();
    if (cleanTool.isEmpty())
        return false;
    if (grantCaps.contains(cleanTool) || grantCaps.contains(QStringLiteral("mcp.tool:") + cleanTool))
        return true;

    static const QSet<QString> kReadTools{
        QStringLiteral("bezz_get_state"),
        QStringLiteral("bezz_list_channels"),
        QStringLiteral("bezz_get_playlist"),
        QStringLiteral("bezz_search_sources"),
        QStringLiteral("bezz_list_cast_targets"),
        QStringLiteral("bezz_search_community_playlists"),
        QStringLiteral("bezz_monitor_community_feed"),
        QStringLiteral("bezz_search_library"),
        QStringLiteral("bezz_vault_list"),
        QStringLiteral("bezz_vault_transfers"),
        QStringLiteral("bezz_playlist_link_status"),
    };
    if (kReadTools.contains(cleanTool)
        && (grantCaps.contains(QStringLiteral("mcp:read")) || grantCaps.contains(QStringLiteral("mcp.tools.read")))) {
        return true;
    }
    if (!kReadTools.contains(cleanTool)
        && (grantCaps.contains(QStringLiteral("mcp:write")) || grantCaps.contains(QStringLiteral("mcp.tools.write")))) {
        return true;
    }
    if (herdr.socketVerified && !herdr.paneId.isEmpty() && grantCaps.contains(QStringLiteral("herdr.pane:") + herdr.paneId))
        return grantCaps.contains(cleanTool) || (kReadTools.contains(cleanTool) && grantCaps.contains(QStringLiteral("mcp:read")));
    return false;
}

void RocksDaemon::recordMcpSideEffects(const QString &toolName, const QJsonObject &args,
                                        QJsonObject &rpcResponse, const QString &callerId, const QString &sessionId) {
    QJsonObject resObj = rpcResponse.value(QStringLiteral("result")).toObject();
    QJsonArray content = resObj.value(QStringLiteral("content")).toArray();
    if (!content.isEmpty()) {
        const QJsonDocument payloadDoc = QJsonDocument::fromJson(content.first().toObject().value(QStringLiteral("text")).toString().toUtf8());
        if (payloadDoc.isObject()) {
            QJsonObject payload = payloadDoc.object();
            if (payload.value(QStringLiteral("error")).toString() == QLatin1String("exception_gate_required")) {
                const QString cid = payload.value(QStringLiteral("challenge_id")).toString();
                const auto challenge = m_actionGate->getChallenge(cid);
                if (challenge && challenge->status == QLatin1String("pending") && challenge->actionKind == toolName
                    && !m_pendingGates.contains(cid)) {
                    PendingGateRecord rec;
                    rec.challengeId = cid;
                    rec.toolName = toolName;
                    rec.arguments = args;
                    rec.summary = QStringLiteral("Approve destructive action %1").arg(toolName);
                    rec.createdAtMs = challenge->createdAtMs;
                    if (requiresMcpRetry(toolName)) {
                        // A normally stateless read can become gated by taint.
                        // Do not present an approval with no bound HTTP owner.
                        if (callerId == QLatin1String("http-bearer") || callerId.startsWith(QLatin1String("session:"))) {
                            std::lock_guard<std::mutex> lock(m_sessionOwnersMutex);
                            if (sessionId.isEmpty() || m_mcpSessionOwners.value(sessionId) != callerId) {
                                rpcResponse = makeJsonRpcError(rpcResponse.value(QStringLiteral("id")),
                                    kJsonRpcAccessDenied, QStringLiteral("mcp_session_required"));
                                return;
                            }
                        }
                        rec.retryCaller = callerId;
                        rec.retrySession = sessionId;
                        rec.expiresAtMs = challenge->expiresAtMs;
                        payload.insert(QStringLiteral("retry_after_approval"), true);
                        payload.insert(QStringLiteral("retry_meta_field"), QStringLiteral("io.omarchy/exceptionGateChallengeId"));
                        QJsonObject item = content.first().toObject();
                        item.insert(QStringLiteral("text"), QString::fromUtf8(QJsonDocument(payload).toJson(QJsonDocument::Compact)));
                        content[0] = item;
                        resObj.insert(QStringLiteral("content"), content);
                        rpcResponse.insert(QStringLiteral("result"), resObj);
                    }
                    m_pendingGates.insert(cid, rec);
                    emit pendingExceptionGatesChanged();
                }
            }
        }
    }

    const QJsonArray pendElics = resObj.value(QStringLiteral("_meta"))
                                     .toObject()
                                     .value(QString::fromLatin1(kMcpMetaPendingElicitations))
                                     .toArray();
    for (const QJsonValue &ev : pendElics) {
        const QJsonObject eo = ev.toObject();
        const QString eid = eo.value(QStringLiteral("elicitationId")).toString();
        if (eid.isEmpty())
            continue;
        PendingElicitationRecord rec;
        rec.spec.elicitationId = eid;
        rec.spec.mode = eo.value(QStringLiteral("mode")).toString();
        rec.spec.message = eo.value(QStringLiteral("message")).toString();
        rec.spec.requestedSchema = eo.value(QStringLiteral("requestedSchema")).toObject();
        rec.spec.url = eo.value(QStringLiteral("url")).toString();
        rec.spec.taskId = eo.value(QStringLiteral("taskId")).toString();
        rec.callerId = callerId;
        m_pendingElicitations.insert(eid, rec);
        emit pendingElicitationsChanged();
    }
}

PeerProvenance RocksDaemon::makeLoopbackHttpPeer() {
    PeerProvenance httpPeer;
    httpPeer.verified = false;
    httpPeer.authChannel = PeerAuthChannel::LoopbackBearerToken;
    httpPeer.uid = ::geteuid();
    httpPeer.gid = ::getegid();
    httpPeer.pid = -1;
    httpPeer.pidfd = -1;
    httpPeer.startTimeTicks = 0;
    httpPeer.isTrustedUiScope = false;
    httpPeer.callerLabel = QStringLiteral("http-loopback");
    return httpPeer;
}

QJsonObject RocksDaemon::dispatchMcpRpc(
    const QJsonObject &request,
    const PeerProvenance &peer,
    const QString &protocolHeader,
    const QString &sessionHeader
) {
    auto syncResp = std::make_shared<QJsonObject>();
    dispatchMcpRpcAsync(
        request,
        peer,
        [syncResp](const QJsonObject &resp) { *syncResp = resp; },
        {},
        protocolHeader,
        sessionHeader);
    return *syncResp;
}

void RocksDaemon::dispatchMcpRpcAsync(
    const QJsonObject &request,
    const PeerProvenance &peer,
    std::function<void(const QJsonObject &resp)> respond,
    std::function<void(const QString &method, const QJsonObject &params)> notify,
    const QString &protocolHeader,
    const QString &sessionHeader,
    const QString &connectionId,
    std::stop_token transportStopToken
) {
    auto finish = [&](const QJsonObject &resp) {
        if (respond)
            respond(resp);
    };

    const QJsonValue id = request.value(QStringLiteral("id"));
    const bool isLoopbackBearer = (peer.authChannel == PeerAuthChannel::LoopbackBearerToken);
    const bool peerAuthorized =
        (peer.verified && peer.uid == ::geteuid())
        || (isLoopbackBearer && peer.uid == ::geteuid());
    if (!peerAuthorized) {
        finish(makeJsonRpcError(id, kJsonRpcAccessDenied, QStringLiteral("peer provenance verification failed")));
        return;
    }

    PeerProvenance effectivePeer = peer;
    if (isLoopbackBearer) {
        effectivePeer.verified = false;
        effectivePeer.pid = -1;
        effectivePeer.pidfd = -1;
        effectivePeer.startTimeTicks = 0;
        effectivePeer.isTrustedUiScope = false;
    }

    const QString method = request.value(QStringLiteral("method")).toString().trimmed();
    const QJsonObject params = request.value(QStringLiteral("params")).toObject();
    const QJsonObject meta = params.value(QStringLiteral("_meta")).toObject();
    if ((method == QLatin1String("tools/call")
         || method == QLatin1String("elicitation/respond")
         || method == QLatin1String("resources/read")
         || method.startsWith(QLatin1String("tasks/")))
        && (effectivePeer.isSandboxProcess || effectivePeer.isBrowserOrigin)) {
        finish(makeJsonRpcError(id, kJsonRpcAccessDenied, QStringLiteral("sandboxed or browser peer denied MCP execution")));
        return;
    }

    // Attenuated RuntimeGrant verification (`rg_...`) and daemon-verified `herdr` 0.9.5 pane scoping.
    // SECURITY: NEVER read `herdr` pane_id/active from untrusted caller JSON `_meta` or resolve a
    // bare `grant_id` string alone from SQLite — callers MUST present the signed RuntimeGrant!
    HerdrContext verifiedHerdr;
    const QJsonValue grantMeta = meta.value(QStringLiteral("omarchy.dev/runtimeGrant"));
    const QString rawGrantIdHint = !meta.value(QStringLiteral("grant_id")).toString().trimmed().isEmpty()
                                       ? meta.value(QStringLiteral("grant_id")).toString().trimmed()
                                       : params.value(QStringLiteral("grant_id")).toString().trimmed();

    QJsonObject presentedGrantObj;
    bool sawNonObjectGrant = false;
    if (grantMeta.isObject()) {
        presentedGrantObj = grantMeta.toObject();
    } else if (grantMeta.isString()) {
        const QString s = grantMeta.toString().trimmed();
        const QJsonDocument doc = QJsonDocument::fromJson(s.toUtf8());
        if (doc.isObject())
            presentedGrantObj = doc.object();
        else if (!s.isEmpty())
            sawNonObjectGrant = true;
    }
    if (!presentedGrantObj.isEmpty() || sawNonObjectGrant || !rawGrantIdHint.isEmpty()) {
        if (presentedGrantObj.isEmpty()) {
            finish(makeJsonRpcError(id, kJsonRpcAccessDenied, QStringLiteral("signed_runtime_grant_required")));
            return;
        }

        const std::optional<RuntimeGrant> parsedGrant = RuntimeGrant::fromJson(presentedGrantObj);
        if (!parsedGrant.has_value()) {
            finish(makeJsonRpcError(id, kJsonRpcAccessDenied, QStringLiteral("runtime_grant_invalid_or_missing")));
            return;
        }

        RuntimeGrantVerifyOptions verifyOpts;
        verifyOpts.trustedPublicKeysB64 = {m_signer->ed25519PubkeyB64()};
        if (parsedGrant->subject.id == QLatin1String("herdr")
            || parsedGrant->scope.audience.startsWith(QLatin1String("herdr:"))) {
            if (effectivePeer.authChannel == PeerAuthChannel::LoopbackBearerToken
                || effectivePeer.callerLabel == QLatin1String("http-loopback")) {
                finish(makeJsonRpcError(id, kJsonRpcAccessDenied, QStringLiteral("herdr_http_loopback_forbidden")));
                return;
            }
            if (!parsedGrant->scope.audience.startsWith(QLatin1String("herdr:"))) {
                finish(makeJsonRpcError(id, kJsonRpcAccessDenied, QStringLiteral("herdr_audience_required")));
                return;
            }
            const QString targetPaneId = parsedGrant->scope.audience.mid(6).trimmed();
            if (!isValidHerdrPaneId(targetPaneId)) {
                finish(makeJsonRpcError(id, kJsonRpcAccessDenied, QStringLiteral("herdr_audience_invalid")));
                return;
            }

            const QString daemonHerdrSock = !m_options.herdrSocketPath.trimmed().isEmpty()
                                                ? QDir::cleanPath(m_options.herdrSocketPath.trimmed())
                                                : HerdrContext::detect().socketPath;
            if (!isVerifiedOwnerSocket(daemonHerdrSock)) {
                finish(makeJsonRpcError(id, kJsonRpcAccessDenied, QStringLiteral("herdr_verification_required")));
                return;
            }
            if (effectivePeer.pid <= 0 || effectivePeer.startTimeTicks == 0) {
                finish(makeJsonRpcError(id, kJsonRpcAccessDenied, QStringLiteral("herdr_peer_identity_required")));
                return;
            }

            QString herdrErr;
            const bool peerOk = m_herdrPeerVerifier
                                    ? m_herdrPeerVerifier(daemonHerdrSock, effectivePeer.pid, effectivePeer.startTimeTicks, targetPaneId, &herdrErr)
                                    : verifyPeerViaHerdrSocket(daemonHerdrSock, effectivePeer.pid, effectivePeer.startTimeTicks, targetPaneId, &herdrErr);
            if (!peerOk) {
                finish(makeJsonRpcError(
                    id,
                    kJsonRpcAccessDenied,
                    herdrErr.isEmpty() ? QStringLiteral("herdr_pane_mismatch_or_unverified") : herdrErr));
                return;
            }

            verifiedHerdr.active = true;
            verifiedHerdr.paneId = targetPaneId;
            verifiedHerdr.socketPath = daemonHerdrSock;
            verifiedHerdr.socketVerified = true;

            verifyOpts.requiredSubjectId = QStringLiteral("herdr");
            verifyOpts.requiredAudience = QStringLiteral("herdr:") + targetPaneId;
        } else {
            verifyOpts.requiredSubjectId = QStringLiteral("mcp.sock");
        }
        const RuntimeGrantVerifyResult vr = m_grantStore->verifyLocalGrant(*parsedGrant, verifyOpts);
        if (!vr.ok) {
            finish(makeJsonRpcError(id, kJsonRpcAccessDenied, vr.errorCode.isEmpty() ? QStringLiteral("runtime_grant_denied") : vr.errorCode, vr.toJson()));
            return;
        }

        if (method == QLatin1String("tools/call")) {
            const QString toolName = params.value(QStringLiteral("name")).toString().trimmed();
            if (!isCapabilityPermittedByGrant(vr.capabilities, toolName, verifiedHerdr)) {
                finish(makeJsonRpcError(id, kJsonRpcAccessDenied, QStringLiteral("runtime_grant_capability_denied")));
                return;
            }
        }
    } else if (m_options.requireRuntimeGrant && method == QLatin1String("tools/call")) {
        finish(makeJsonRpcError(id, kJsonRpcAccessDenied, QStringLiteral("runtime_grant_required")));
        return;
    }

    QString effProto = protocolHeader.trimmed();
    if (effProto.isEmpty())
        effProto = meta.value(QString::fromLatin1(kMcpMetaProtocolVersion)).toString().trimmed();
    if (effProto.isEmpty())
        effProto = meta.value(QStringLiteral("Mcp-Protocol-Version")).toString().trimmed();
    if (effProto.isEmpty())
        effProto = meta.value(QStringLiteral("mcp-protocol-version")).toString().trimmed();

    QString effSess;
    if (method != QLatin1String("initialize")) {
        if (isLoopbackBearer) {
            effSess = sessionHeader.trimmed();
        } else if (effectivePeer.verified
                   && !effectivePeer.isSandboxProcess
                   && !effectivePeer.isBrowserOrigin) {
            effSess = sessionHeader.trimmed();
            if (effSess.isEmpty())
                effSess = meta.value(QStringLiteral("sessionId")).toString().trimmed();
            if (effSess.isEmpty())
                effSess = meta.value(QStringLiteral("io.modelcontextprotocol/sessionId")).toString().trimmed();
        }
    }

    McpRequestContext ctx;
    ctx.protocolVersion = effProto;
    ctx.sessionId = effSess;
    ctx.connectionId = connectionId;
    ctx.provenance = effectivePeer;
    ctx.callerPid = effectivePeer.pid;
    ctx.callerId = deriveCallerId(effectivePeer, effSess);
    {
        // Bind TaintLatch strictly to caller principal (verified PID/startTime or loopback bearer),
        // NEVER to rotatable Mcp-Session-Id, so session rotation or 2026-07-28 stateless calls
        // cannot reset taint. Never evict a tainted latch; fail closed if all 128 slots are tainted.
        const QString latchKey = isLoopbackBearer
                                     ? QStringLiteral("http-loopback-principal")
                                     : (effectivePeer.verified
                                            ? QStringLiteral("pid:%1:%2:%3")
                                                  .arg(effectivePeer.uid)
                                                  .arg(effectivePeer.pid)
                                                  .arg(effectivePeer.startTimeTicks)
                                            : ctx.callerId);
        std::lock_guard<std::mutex> lock(m_sessionOwnersMutex);
        auto it = m_sessionTaintLatches.find(latchKey);
        if (it == m_sessionTaintLatches.end()) {
            if (m_sessionTaintLatches.size() >= 128) {
                bool evictedClean = false;
                for (auto ev = m_sessionTaintLatches.begin(); ev != m_sessionTaintLatches.end(); ++ev) {
                    if (ev.value() && !ev.value()->blocksPersistentMemoryWrite()) {
                        m_sessionTaintLatches.erase(ev);
                        evictedClean = true;
                        break;
                    }
                }
                if (!evictedClean) {
                    auto failClosedLatch = std::make_shared<TaintLatch>(ContextTaintLevel::EphemeralRemote);
                    ctx.taintLatch = failClosedLatch;
                }
            }
            if (!ctx.taintLatch) {
                auto latch = std::make_shared<TaintLatch>();
                it = m_sessionTaintLatches.insert(latchKey, latch);
                ctx.taintLatch = it.value();
            }
        } else {
            ctx.taintLatch = it.value();
        }
    }

    if (!effSess.isEmpty()) {
        bool rejectedSession = false;
        {
            std::lock_guard<std::mutex> lock(m_sessionOwnersMutex);
            if (m_terminatedMcpSessions.contains(effSess)) {
                rejectedSession = true;
            } else if (const auto it = m_mcpSessionOwners.constFind(effSess);
                       it != m_mcpSessionOwners.constEnd() && it.value() != ctx.callerId) {
                rejectedSession = true;
            }
        }
        if (rejectedSession) {
            if (!request.contains(QStringLiteral("id")))
                finish(QJsonObject{});
            else
                finish(makeJsonRpcError(id, -32001, QStringLiteral("unknown_mcp_session")));
            return;
        }
    }

    QPointer<RocksDaemon> self(this);
    const QString toolName = params.value(QStringLiteral("name")).toString().trimmed();
    const QJsonObject toolArgs = params.value(QStringLiteral("arguments")).toObject();
    const QString callerId = ctx.callerId;
    const QString approvedId = McpLoopbackServer::extractApprovedChallengeId(params);
    QJsonObject dispatchRequest = request;
    if (method == QLatin1String("tools/call") && requiresMcpRetry(toolName)) {
        // Stateless reads remain available until an approval is needed.
        if (isLoopbackBearer && (requiresHttpSession(toolName) || !approvedId.isEmpty())) {
            bool owned = false;
            {
                std::lock_guard<std::mutex> lock(m_sessionOwnersMutex);
                owned = !effSess.isEmpty() && m_mcpSessionOwners.value(effSess) == callerId;
            }
            if (!owned) {
                finish(makeJsonRpcError(id, kJsonRpcAccessDenied, QStringLiteral("mcp_session_required")));
                return;
            }
        }
        const qint64 now = QDateTime::currentMSecsSinceEpoch();
        for (auto it = m_approvedMcpRetries.begin(); it != m_approvedMcpRetries.end();) {
            if (it->expiresAtMs <= now)
                it = m_approvedMcpRetries.erase(it);
            else
                ++it;
        }
        if (!approvedId.isEmpty()) {
            const auto it = m_approvedMcpRetries.find(approvedId);
            if (it == m_approvedMcpRetries.end() || it->retryCaller != callerId || it->retrySession != effSess
                || it->toolName != toolName || it->arguments != toolArgs) {
                finish(makeJsonRpcError(id, kJsonRpcAccessDenied, QStringLiteral("approved_retry_required")));
                return;
            }
            // Kit must redeem this exact exception before invoking the handler.
            // A second grant must never substitute for single-use redemption.
            QJsonObject retryMeta = meta;
            retryMeta.remove(QString::fromLatin1(kMcpMetaAuthorityGrantChain));
            QJsonObject retryParams = params;
            retryParams.insert(QStringLiteral("_meta"), retryMeta);
            dispatchRequest.insert(QStringLiteral("params"), retryParams);
            m_approvedMcpRetries.erase(it);
        }
    }
    // Latch session TaintLatch synchronously PRE-DISPATCH whenever an open-world external
    // read tool is invoked so concurrent/async calls cannot race past prompt-injection defenses.
    // Tier 1 SessionBatchGrant external tools (`bezz_vault_pull`, `bezz_playlist_link_accept`,
    // `bezz_playlist_link_sync`) latch post-gate once authorized so they do not self-taint before
    // their own SessionBatchGrant check.
    if (method == QLatin1String("tools/call") && ctx.taintLatch) {
        static const QSet<QString> kTaintingExternalTools{
            QStringLiteral("bezz_search_sources"),
            QStringLiteral("bezz_search_community_playlists"),
            QStringLiteral("bezz_import_community_playlist"),
            QStringLiteral("bezz_monitor_community_feed"),
            QStringLiteral("bezz_expand_playlist"),
        };
        if (kTaintingExternalTools.contains(toolName)) {
            ctx.taintLatch->observe(
                ContextTaintLevel::EphemeralRemote,
                toolName,
                QStringLiteral("external:mcp-read"));
        }
    }
    using StopCb = std::stop_callback<std::function<void()>>;
    std::shared_ptr<StopCb> cancelBridge;
    const QString reqCancelKey = scopedMcpCancelKey(ctx, id);
    if (!reqCancelKey.isEmpty() && transportStopToken.stop_possible()) {
        QPointer<McpServer> mcpGuard(m_mcpServer.get());
        cancelBridge = std::make_shared<StopCb>(
            transportStopToken,
            std::function<void()>([mcpGuard, reqCancelKey]() {
                if (!mcpGuard)
                    return;
                QMetaObject::invokeMethod(
                    mcpGuard.data(),
                    [mcpGuard, reqCancelKey]() {
                        if (mcpGuard)
                            (void)mcpGuard->cancellationRegistry().cancel(reqCancelKey);
                    },
                    Qt::QueuedConnection);
            }));
    }
    const McpLoopbackServer::ScopedApprovedChallengeId challengeScope(approvedId);
    m_mcpServer->handleJsonRpcAsync(
        dispatchRequest,
        ctx,
        [self, method, toolName, toolArgs, callerId, effSess, isLoopbackBearer, cancelBridge, respond = std::move(respond)](QJsonObject resp) mutable {
            cancelBridge.reset();
            if (self && method == QLatin1String("initialize") && !resp.contains(QStringLiteral("error"))) {
                const QString newSid = resp.value(QStringLiteral("result"))
                                           .toObject()
                                           .value(QStringLiteral("sessionId"))
                                           .toString()
                                           .trimmed();
                if (!newSid.isEmpty()) {
                    const QString owner = isLoopbackBearer ? (QStringLiteral("session:") + newSid) : callerId;
                    std::lock_guard<std::mutex> lock(self->m_sessionOwnersMutex);
                    self->m_terminatedMcpSessions.remove(newSid);
                    self->m_mcpSessionOwners.insert(newSid, owner);
                }
            }
            if (self && self->isRunning() && method == QLatin1String("tools/call"))
                self->recordMcpSideEffects(toolName, toolArgs, resp, callerId, effSess);
            if (respond)
                respond(resp);
        },
        std::move(notify));
}

QJsonObject RocksDaemon::dispatchControlRpc(
    const QString &method,
    const QJsonValue &params,
    const QJsonValue &id,
    const PeerProvenance &peer
) {
    if (!peer.verified || peer.uid != ::geteuid())
        return makeJsonRpcError(id, kJsonRpcAccessDenied, QStringLiteral("peer provenance verification failed"));
    if (peer.isSandboxProcess || peer.isBrowserOrigin)
        return makeJsonRpcError(id, kJsonRpcAccessDenied, QStringLiteral("sandboxed or browser peer denied access to control socket"));

    const bool isPrivilegedControl =
        method == QLatin1String("grants.mint")
        || method == QLatin1String("grants.revoke")
        || method == QLatin1String("grants.list")
        || method == QLatin1String("gate.challenge")
        || method == QLatin1String("gate.resolve")
        || method == QLatin1String("elicitation.respond")
        || method == QLatin1String("policy.set")
        || method == QLatin1String("threads.upsert")
        || method == QLatin1String("daemon.shutdown");

    if (isPrivilegedControl && !peer.isTrustedUiScope)
        return makeJsonRpcError(id, kJsonRpcAccessDenied, QStringLiteral("trusted UI scope required"));

    const QJsonObject p = params.toObject();
    if (method == QLatin1String("health.v2")) {
        QJsonObject obj = healthReport().toJson();
        obj.insert(QStringLiteral("sockets"), QJsonObject{
                                                  {QStringLiteral("acp"), m_acpSocketPath},
                                                  {QStringLiteral("mcp"), m_mcpSocketPath},
                                                  {QStringLiteral("control"), m_controlSocketPath},
                                              });
        obj.insert(QStringLiteral("loopback_tcp_enabled"), isLoopbackHttpListening());
        obj.insert(QStringLiteral("loopback_origin"), loopbackHttpOrigin());
        obj.insert(QStringLiteral("herdr"), HerdrContext::detect().toJson());
        obj.insert(QStringLiteral("agents_manifest"), m_bezzManifestPath);
        return makeJsonRpcResult(id, obj);
    }
    if (method == QLatin1String("grants.mint"))
        return handleGrantsMint(id, p, peer);
    if (method == QLatin1String("grants.verify"))
        return handleGrantsVerify(id, p);
    if (method == QLatin1String("grants.revoke"))
        return handleGrantsRevoke(id, p);
    if (method == QLatin1String("grants.list"))
        return handleGrantsList(id, p);
    if (method == QLatin1String("gate.list"))
        return handleGateList(id, peer);
    if (method == QLatin1String("gate.challenge"))
        return handleGateChallenge(id, p);
    if (method == QLatin1String("gate.resolve"))
        return handleGateResolve(id, p, peer);
    if (method == QLatin1String("elicitation.list"))
        return handleElicitationList(id, peer);
    if (method == QLatin1String("elicitation.respond")) {
        const QString eid = p.value(QStringLiteral("elicitationId")).toString().trimmed();
        if (!m_pendingElicitations.contains(eid))
            return makeJsonRpcError(id, kJsonRpcInvalidParams, QStringLiteral("elicitation_not_found"));

        const PendingElicitationRecord rec = m_pendingElicitations.value(eid);
        McpRequestContext ctx;
        ctx.protocolVersion = QString::fromLatin1(kMcpVersion2026);
        ctx.provenance = peer;
        ctx.callerPid = peer.pid;
        ctx.callerId = rec.callerId;
        const QJsonObject req{
            {QStringLiteral("jsonrpc"), QStringLiteral("2.0")},
            {QStringLiteral("id"), id},
            {QStringLiteral("method"), QStringLiteral("elicitation/respond")},
            {QStringLiteral("params"), p},
        };
        const QJsonObject resp = m_mcpServer->handleJsonRpc(req, ctx);
        if (!resp.contains(QStringLiteral("error"))
            && resp.value(QStringLiteral("result")).toObject().value(QStringLiteral("ok")).toBool(false)) {
            m_pendingElicitations.remove(eid);
            emit pendingElicitationsChanged();
        }
        return resp;
    }
    if (method == QLatin1String("policy.list"))
        return handlePolicyList(id, p);
    if (method == QLatin1String("policy.set"))
        return handlePolicySet(id, p);
    if (method == QLatin1String("threads.list"))
        return handleThreadsList(id, p);
    if (method == QLatin1String("threads.upsert"))
        return handleThreadsUpsert(id, p);
    if (method == QLatin1String("agents.card"))
        return makeJsonRpcResult(id, signedAgentCard());
    if (method == QLatin1String("mesh.status"))
        return handleMeshStatus(id);
    if (method == QLatin1String("daemon.shutdown")) {
        QTimer::singleShot(10, this, [this] { emit shutdownRequested(); });
        return makeJsonRpcResult(id, QJsonObject{{QStringLiteral("ok"), true}, {QStringLiteral("shutting_down"), true}});
    }
    return makeJsonRpcError(id, kJsonRpcMethodNotFound, QStringLiteral("Method not found: ") + method);
}

QJsonObject RocksDaemon::handleGrantsMint(const QJsonValue &id, const QJsonObject &params, const PeerProvenance &peer) {
    (void)peer;
    const HerdrContext herdr = HerdrContext::detect();
    MintRuntimeGrantRequest req;
    req.explicitGrantId = params.value(QStringLiteral("grant_id")).toString();
    req.issuerKind = QStringLiteral("omarchy-rocks");
    req.subjectId = params.value(QStringLiteral("subject_id")).toString().trimmed();
    req.audience = params.value(QStringLiteral("audience")).toString().trimmed();
    if (req.subjectId.isEmpty())
        req.subjectId = (req.audience.startsWith(QLatin1String("herdr:")) || (herdr.socketVerified && !herdr.paneId.isEmpty()))
                            ? QStringLiteral("herdr")
                            : QStringLiteral("mcp.sock");
    req.missionId = params.value(QStringLiteral("mission_id")).toString(QStringLiteral("bezz-session")).trimmed();
    if (req.audience.isEmpty() && req.subjectId == QLatin1String("herdr") && herdr.socketVerified && !herdr.paneId.isEmpty())
        req.audience = QStringLiteral("herdr:") + herdr.paneId;
    req.trustTier = params.value(QStringLiteral("trust_tier")).toString(QStringLiteral("T1")).trimmed();
    req.txnContextHash = params.value(QStringLiteral("txn_context_hash")).toString().trimmed();
    req.grantChainRef = params.value(QStringLiteral("grant_chain_ref")).toString().trimmed();
    if (params.contains(QStringLiteral("expires_in_ms")))
        req.expiresInMs = params.value(QStringLiteral("expires_in_ms")).toInteger();
    for (const QJsonValue &v : params.value(QStringLiteral("capabilities")).toArray())
        req.capabilities.append(v.toString());
    if (req.capabilities.isEmpty())
        req.capabilities = {QStringLiteral("mcp:read")};

    QString err;
    const auto grant = m_grantStore->mintLocalGrant(req, *m_signer, 0, &err);
    if (!grant.has_value())
        return makeJsonRpcError(id, kJsonRpcInvalidParams, err);
    return makeJsonRpcResult(id, grant->toJson());
}

QJsonObject RocksDaemon::handleGrantsVerify(const QJsonValue &id, const QJsonObject &params) {
    const QJsonObject grantObj = params.value(QStringLiteral("grant")).toObject();
    QString parseErr;
    const auto grant = RuntimeGrant::fromJson(grantObj, &parseErr);
    if (!grant.has_value())
        return makeJsonRpcError(id, kJsonRpcInvalidParams, parseErr);
    RuntimeGrantVerifyOptions opts;
    opts.trustedPublicKeysB64 = {m_signer->ed25519PubkeyB64()};
    opts.requiredMissionId = params.value(QStringLiteral("required_mission_id")).toString();
    opts.requiredSubjectId = params.value(QStringLiteral("required_subject_id")).toString();
    opts.requiredAudience = params.value(QStringLiteral("required_audience")).toString();
    opts.requiredTxnContextHash = params.value(QStringLiteral("required_txn_context_hash")).toString();
    for (const QJsonValue &v : params.value(QStringLiteral("required_capabilities")).toArray())
        opts.requiredCapabilities.append(v.toString());
    return makeJsonRpcResult(id, m_grantStore->verifyLocalGrant(*grant, opts).toJson());
}

QJsonObject RocksDaemon::handleGrantsRevoke(const QJsonValue &id, const QJsonObject &params) {
    const QString gid = params.value(QStringLiteral("grant_id")).toString().trimmed();
    const QString reason = params.value(QStringLiteral("reason")).toString(QStringLiteral("operator_revoked"));
    const RevokeGrantResult res = m_grantStore->revokeGrant(gid, reason, m_signer.get());
    if (!res.ok)
        return makeJsonRpcError(id, kJsonRpcInvalidParams, res.error);
    return makeJsonRpcResult(id, QJsonObject{
        {QStringLiteral("ok"), true},
        {QStringLiteral("grant_id"), res.grantId},
        {QStringLiteral("cascade_count"), res.cascadeCount},
        {QStringLiteral("revoked_grant_ids"), QJsonArray::fromStringList(res.revokedGrantIds)},
        {QStringLiteral("receipt_id"), res.receiptId},
    });
}

QJsonObject RocksDaemon::handleGrantsList(const QJsonValue &id, const QJsonObject &params) {
    const bool includeRevoked = params.value(QStringLiteral("include_revoked")).toBool(false);
    const bool includeExpired = params.value(QStringLiteral("include_expired")).toBool(false);
    const auto list = m_grantStore->listGrants(
        includeRevoked,
        params.value(QStringLiteral("limit")).toInt(100),
        includeExpired);
    QJsonArray arr;
    for (const auto &g : list)
        arr.append(g.toJson());
    return makeJsonRpcResult(id, QJsonObject{{QStringLiteral("grants"), arr}});
}

QJsonObject RocksDaemon::handleGateList(const QJsonValue &id, const PeerProvenance &peer) {
    QJsonArray arr;
    for (auto it = m_pendingGates.begin(); it != m_pendingGates.end();) {
        const auto ch = m_actionGate->getChallenge(it.key());
        if (!ch.has_value() || ch->status != QLatin1String("pending")) {
            it = m_pendingGates.erase(it);
            continue;
        }
        QJsonObject obj = ch->toPublicJson();
        obj.insert(QStringLiteral("tool_name"), it.value().toolName);
        if (peer.verified && peer.isTrustedUiScope)
            obj.insert(QStringLiteral("nonce"), ch->nonce);
        arr.append(obj);
        ++it;
    }
    return makeJsonRpcResult(id, QJsonObject{{QStringLiteral("challenges"), arr}});
}

QJsonObject RocksDaemon::handleGateChallenge(const QJsonValue &id, const QJsonObject &params) {
    GateChallengeRequest req;
    req.tier = parseGateTier(params.value(QStringLiteral("tier")).toString(QStringLiteral("exception_gate"))).value_or(GateTier::ExceptionGate);
    req.actionKind = params.value(QStringLiteral("action_kind")).toString();
    req.riskClass = params.value(QStringLiteral("risk_class")).toString(QStringLiteral("destructive"));
    req.contextId = params.value(QStringLiteral("context_id")).toString(m_options.activeContextId);
    req.scope = params.value(QStringLiteral("scope")).toString();
    req.summary = params.value(QStringLiteral("summary")).toString();
    req.payload = params.value(QStringLiteral("payload")).toObject();
    if (params.contains(QStringLiteral("ttl_ms")))
        req.ttlMs = params.value(QStringLiteral("ttl_ms")).toInteger(ActionGate::kDefaultChallengeTtlMs);
    req.maxOps = params.value(QStringLiteral("max_ops")).toInt(0);
    for (const QJsonValue &sv : params.value(QStringLiteral("scopes")).toArray()) {
        const QString s = sv.toString().trimmed();
        if (!s.isEmpty())
            req.scopes.append(s);
    }
    req.audience = params.value(QStringLiteral("audience")).toString().trimmed();
    req.txnContextHash = params.value(QStringLiteral("txn_context_hash")).toString().trimmed();
    req.originApp = params.value(QStringLiteral("origin_app")).toString().trimmed();
    req.targetApp = params.value(QStringLiteral("target_app")).toString().trimmed();

    if (req.actionKind == QLatin1String("bezz_publish_playlist"))
        return makeJsonRpcError(id, kJsonRpcInvalidParams, QStringLiteral("mcp_request_required"));
    // gate.challenge belongs to this daemon. Mesh approvals must originate on the
    // mesh service, which owns its own single-use nonce and signed handback.
    if ((!req.originApp.isEmpty() && req.originApp != m_identity.appId)
        || (!req.targetApp.isEmpty() && req.targetApp != m_identity.appId)
        || params.value(QStringLiteral("route_via_mesh")).toBool())
        return makeJsonRpcError(id, kJsonRpcInvalidParams, QStringLiteral("local_gate_forwarding_unsupported"));
    const GateChallenge ch = m_actionGate->createChallenge(req);
    PendingGateRecord rec;
    rec.challengeId = ch.challengeId;
    rec.toolName = req.actionKind;
    rec.arguments = req.payload;
    rec.summary = req.summary;
    rec.createdAtMs = ch.createdAtMs;
    m_pendingGates.insert(ch.challengeId, rec);
    emit pendingExceptionGatesChanged();
    return makeJsonRpcResult(id, ch.toPublicJson());
}

QJsonObject RocksDaemon::handleGateResolve(const QJsonValue &id, const QJsonObject &params, const PeerProvenance &peer) {
    const QString cid = params.value(QStringLiteral("challenge_id")).toString().trimmed();
    const QString nonce = params.value(QStringLiteral("nonce")).toString().trimmed();
    const QString dec = params.value(QStringLiteral("decision")).toString(QStringLiteral("deny")).trimmed().toLower();
    const QString authMethod = params.value(QStringLiteral("auth_method")).toString(QStringLiteral("trusted_ui"));
    GateResolutionAction act = GateResolutionAction::Deny;
    if (dec == QLatin1String("approve"))
        act = GateResolutionAction::Approve;
    else if (dec == QLatin1String("cancel"))
        act = GateResolutionAction::Cancel;

    const auto existing = m_actionGate->getChallenge(cid);
    const GateVerdict v = (existing.has_value() && existing->tier == GateTier::SessionBatchGrant)
                              ? m_actionGate->resolveSessionBatchGrant(cid, nonce, act, peer, authMethod, /*allowCliOptIn=*/false)
                              : m_actionGate->resolveExceptionGate(cid, nonce, act, peer, authMethod);
    if (!v.ok) {
        // Kit persists expiration during resolution. Drop only terminal
        // challenges and retain retryable failures such as an early click.
        const auto current = m_actionGate->getChallenge(cid);
        const bool terminal = !current || current->status != QLatin1String("pending");
        if (terminal && m_pendingGates.remove(cid))
            emit pendingExceptionGatesChanged();
        QJsonObject details = v.toJson();
        details.insert(QStringLiteral("terminal"), terminal);
        return makeJsonRpcError(id, kJsonRpcAccessDenied, v.errorCode, details);
    }

    QJsonObject out = v.toJson();
    if (m_pendingGates.contains(cid)) {
        const PendingGateRecord rec = m_pendingGates.take(cid);
        if (v.allowed && !rec.retryCaller.isEmpty()) {
            m_approvedMcpRetries.insert(cid, rec);
            out.insert(QStringLiteral("retry_required"), true);
            out.insert(QStringLiteral("retry_meta_field"), QStringLiteral("io.omarchy/exceptionGateChallengeId"));
        } else if (v.allowed && existing && existing->tier == GateTier::ExceptionGate
                   && m_deferredToolExecutor && !rec.toolName.isEmpty()) {
            if (!m_actionGate->checkMcpToolCallSpoofGuard(
                    GateTier::ExceptionGate, rec.toolName, rec.arguments, peer, cid, v.proposalDigest).allowed) {
                out.insert(QStringLiteral("execution"), QJsonObject{
                    {QStringLiteral("ok"), false}, {QStringLiteral("error"), QStringLiteral("gate_redemption_failed")}});
            } else {
                out.insert(QStringLiteral("execution"), m_deferredToolExecutor(rec.toolName, rec.arguments));
            }
        }
        emit pendingExceptionGatesChanged();
    }
    return makeJsonRpcResult(id, out);
}

QJsonObject RocksDaemon::handlePolicyList(const QJsonValue &id, const QJsonObject &params) {
    const QVector<PeerAdmissionPolicy> list = m_admissionStore->listPolicies(params.value(QStringLiteral("context_id")).toString());
    QJsonArray arr;
    for (const auto &pol : list)
        arr.append(pol.toJson());
    return makeJsonRpcResult(id, QJsonObject{{QStringLiteral("policies"), arr}});
}

QJsonObject RocksDaemon::handlePolicySet(const QJsonValue &id, const QJsonObject &params) {
    PeerAdmissionPolicy pol;
    pol.peerDid = params.value(QStringLiteral("peer_did")).toString().trimmed();
    pol.contextId = params.value(QStringLiteral("context_id")).toString(m_options.activeContextId).trimmed();
    pol.minAssuranceRung = params.value(QStringLiteral("min_assurance_rung")).toInt(0);
    for (const QJsonValue &v : params.value(QStringLiteral("admit_kinds")).toArray())
        pol.admitKinds.append(v.toString());
    pol.maxInboundTier = parsePrivacyTier(params.value(QStringLiteral("max_inbound_tier")).toString(QStringLiteral("standard")));
    pol.memoryAdmissionMode = parseMemoryAdmissionMode(params.value(QStringLiteral("memory_admission_mode")).toString(QStringLiteral("quarantine_untrusted")))
                                  .value_or(MemoryAdmissionMode::QuarantineUntrusted);
    pol.enabled = params.value(QStringLiteral("enabled")).toBool(true);
    QString err;
    if (!m_admissionStore->upsertPolicy(pol, &err))
        return makeJsonRpcError(id, kJsonRpcInvalidParams, err);
    return makeJsonRpcResult(id, pol.toJson());
}

QJsonObject RocksDaemon::handleThreadsList(const QJsonValue &id, const QJsonObject &params) {
    const auto list = m_store.listThreads(params.value(QStringLiteral("context_id")).toString(), params.value(QStringLiteral("limit")).toInt(100));
    QJsonArray arr;
    for (const auto &t : list)
        arr.append(t.toJson());
    return makeJsonRpcResult(id, QJsonObject{{QStringLiteral("threads"), arr}});
}

QJsonObject RocksDaemon::handleThreadsUpsert(const QJsonValue &id, const QJsonObject &params) {
    ThreadRow row;
    row.threadId = params.value(QStringLiteral("thread_id")).toString().trimmed();
    if (row.threadId.isEmpty())
        row.threadId = QStringLiteral("thr_") + QString::fromLatin1(randomBytes(12).toHex());
    row.contextId = params.value(QStringLiteral("context_id")).toString(m_options.activeContextId).trimmed();
    row.kind = params.value(QStringLiteral("kind")).toString(QStringLiteral("task"));
    row.title = params.value(QStringLiteral("title")).toString();
    QString err;
    if (!m_store.upsertThread(row, &err))
        return makeJsonRpcError(id, kJsonRpcInvalidParams, err);
    const auto stored = m_store.getThread(row.threadId);
    return makeJsonRpcResult(id, stored.has_value() ? stored->toJson() : row.toJson());
}

QJsonObject RocksDaemon::handleMeshStatus(const QJsonValue &id) const {
    const LockDirInspection lockState = PrivacyShieldLock::inspectLockDir(m_options.lockDir, false);
    QJsonObject meshPrivacy;
    bool meshConnected = false;
    QString meshErr;
    if (!m_options.meshSocketPath.isEmpty() && QFileInfo::exists(m_options.meshSocketPath)) {
        MeshClient client(m_options.meshSocketPath);
        const QJsonObject rpcResp = client.privacyStatus({}, 250, &meshErr);
        if (meshErr.isEmpty() && !rpcResp.isEmpty() && !rpcResp.contains(QStringLiteral("error"))) {
            meshPrivacy = rpcResp.contains(QStringLiteral("result")) && rpcResp.value(QStringLiteral("result")).isObject()
                              ? rpcResp.value(QStringLiteral("result")).toObject()
                              : rpcResp;
            meshConnected = true;
        }
    }
    const bool shieldActive = lockState.shieldActive
                              || meshPrivacy.value(QStringLiteral("shield_active")).toBool(false)
                              || meshPrivacy.value(QStringLiteral("existence_hidden")).toBool(false);
    return makeJsonRpcResult(id, QJsonObject{
        {QStringLiteral("mesh_socket"), m_options.meshSocketPath},
        {QStringLiteral("mesh_connected"), meshConnected},
        {QStringLiteral("shield_active"), shieldActive},
        {QStringLiteral("lock_reason"), lockState.reason},
        {QStringLiteral("mesh_privacy"), meshPrivacy},
    });
}

QJsonObject RocksDaemon::handleElicitationList(const QJsonValue &id, const PeerProvenance &peer) const {
    QJsonArray arr;
    const bool fullScope = peer.verified && peer.isTrustedUiScope;
    for (const auto &rec : m_pendingElicitations) {
        if (fullScope) {
            arr.append(rec.spec.toJson());
        } else {
            arr.append(QJsonObject{
                {QStringLiteral("mode"), rec.spec.mode},
                {QStringLiteral("message"), rec.spec.message},
                {QStringLiteral("redacted"), true},
            });
        }
    }
    return makeJsonRpcResult(id, QJsonObject{{QStringLiteral("elicitations"), arr}});
}

QString RocksDaemon::loopbackHttpOrigin() const {
    return isLoopbackHttpListening()
               ? QStringLiteral("http://127.0.0.1:%1").arg(m_loopbackHttpServer->serverPort())
               : QString();
}

bool RocksDaemon::startLoopbackHttpIfOptedIn() {
    if (isLoopbackHttpListening())
        return true;
    if (m_identity.readEnv(QStringLiteral("ENABLE_LOOPBACK_TCP")) != QLatin1String("1"))
        return false;

    const QString effDataDir = m_options.dataDir.isEmpty() ? FsUtil::xdgDataDir(m_identity.appId) : m_options.dataDir;
    const QString effStateDir = m_options.stateDir.isEmpty() ? FsUtil::xdgStateDir(m_identity.appId) : m_options.stateDir;

    QString tok = m_identity.readEnv(QStringLiteral("TOKEN"));
    if (tok.isEmpty()) {
        const QString tokPath = effDataDir + QStringLiteral("/agent-os-token");
        if (const auto existing = FsUtil::readOwnedFileStrict(tokPath, /*requireOwnerOnlyMode=*/true, 4096); existing.has_value()) {
            const QString trimmed = QString::fromUtf8(*existing).trimmed();
            if (trimmed.size() >= 32)
                tok = trimmed;
        }
        if (tok.isEmpty()) {
            tok = QString::fromLatin1(randomBytes(32).toHex());
            FsUtil::ensurePrivateDir0700(effDataDir);
            FsUtil::writeAtomicFile(tokPath, tok.toUtf8() + '\n', /*ownerOnly=*/true);
        }
    }
    m_loopbackToken = tok;

    if (!m_loopbackHttpServer) {
        m_loopbackHttpServer = new QTcpServer(this);
        connect(m_loopbackHttpServer, &QTcpServer::newConnection, this, [this] {
            while (m_loopbackHttpServer && m_loopbackHttpServer->hasPendingConnections()) {
                if (QTcpSocket *sock = m_loopbackHttpServer->nextPendingConnection())
                    handleLoopbackHttpConnection(sock);
            }
        });
    }
    if (!m_loopbackHttpServer->listen(QHostAddress::LocalHost, 0))
        return false;

    FsUtil::ensurePrivateDir0700(effStateDir);
    const QJsonObject rtObj{
        {QStringLiteral("port"), static_cast<int>(m_loopbackHttpServer->serverPort())},
        {QStringLiteral("origin"), loopbackHttpOrigin()},
        {QStringLiteral("pid"), static_cast<qint64>(::getpid())},
    };
    FsUtil::writeAtomicFile(
        effStateDir + QStringLiteral("/runtime.json"),
        QJsonDocument(rtObj).toJson(QJsonDocument::Compact),
        /*ownerOnly=*/true);
    return true;
}

void RocksDaemon::stopLoopbackHttp() {
    if (m_loopbackHttpServer) {
        if (m_loopbackHttpServer->isListening())
            m_loopbackHttpServer->close();
        m_loopbackHttpServer->deleteLater();
        m_loopbackHttpServer = nullptr;
    }
    if (!m_loopbackToken.isEmpty()) {
        OPENSSL_cleanse(m_loopbackToken.data(), static_cast<size_t>(m_loopbackToken.size()) * sizeof(QChar));
        m_loopbackToken.clear();
    }
    if (!m_options.stateDir.isEmpty())
        QFile::remove(m_options.stateDir + QStringLiteral("/runtime.json"));
    if (m_mcpServer)
        m_mcpServer->stopLoopbackHttp();
}

void RocksDaemon::handleLoopbackHttpConnection(QTcpSocket *socket) {
    if (!m_loopbackHttpServer || m_loopbackHttpServer->findChildren<QTcpSocket *>().size() > kMaxLoopbackSockets) {
        connect(socket, &QTcpSocket::disconnected, socket, &QObject::deleteLater);
        sendLoopbackHttpJson(
            socket,
            503,
            "Service Unavailable",
            R"({"error":"service_unavailable","retry_after":1})",
            {},
            {},
            "Retry-After: 1\r\n");
        return;
    }
    auto buf = std::make_shared<QByteArray>();
    auto *idleTimer = new QTimer(socket);
    idleTimer->setSingleShot(true);
    idleTimer->setInterval(kHttpIdleTimeoutMs);
    connect(idleTimer, &QTimer::timeout, socket, [socket] { socket->disconnectFromHost(); });
    idleTimer->start();

    connect(socket, &QTcpSocket::readyRead, this, [this, socket, buf, idleTimer] {
        idleTimer->start();
        const qsizetype maxAllowed = kMaxHttpHeaderBytes + kMaxHttpBodyBytes + 16;
        const qsizetype remaining = maxAllowed - buf->size();
        if (remaining > 0)
            buf->append(socket->read(remaining));
        const qsizetype headerEnd = buf->indexOf("\r\n\r\n");
        if (headerEnd < 0) {
            if (buf->size() > kMaxHttpHeaderBytes) {
                disconnect(socket, &QTcpSocket::readyRead, this, nullptr);
                sendLoopbackHttpJson(socket, 431, "Request Header Fields Too Large", R"({"error":"headers_too_large"})");
                socket->disconnectFromHost();
            }
            return;
        }
        const QByteArray head = buf->left(headerEnd);
        int contentLength = 0;
        bool seenContentLength = false;
        for (const QByteArray &rawLine : head.split('\n')) {
            const QByteArray line = rawLine.trimmed();
            const QByteArray low = line.toLower();
            if (low.startsWith("transfer-encoding:")) {
                disconnect(socket, &QTcpSocket::readyRead, this, nullptr);
                sendLoopbackHttpJson(socket, 400, "Bad Request", R"({"error":"transfer_encoding_unsupported"})");
                return;
            }
            if (low.startsWith("content-length:")) {
                if (seenContentLength) {
                    disconnect(socket, &QTcpSocket::readyRead, this, nullptr);
                    sendLoopbackHttpJson(socket, 400, "Bad Request", R"({"error":"duplicate_content_length"})");
                    return;
                }
                seenContentLength = true;
                bool okLen = false;
                const qint64 parsed = line.mid(15).trimmed().toLongLong(&okLen);
                if (!okLen || parsed < 0 || parsed > kMaxHttpBodyBytes) {
                    disconnect(socket, &QTcpSocket::readyRead, this, nullptr);
                    sendLoopbackHttpJson(socket, 413, "Payload Too Large", R"({"error":"payload_too_large"})");
                    return;
                }
                contentLength = static_cast<int>(parsed);
            }
        }
        if (buf->size() < headerEnd + 4 + contentLength)
            return;
        disconnect(socket, &QTcpSocket::readyRead, this, nullptr);
        idleTimer->stop();
        const QByteArray rawReq = buf->left(headerEnd + 4 + contentLength);
        buf->clear();
        processLoopbackHttpRequest(socket, rawReq);
    });
    connect(socket, &QTcpSocket::disconnected, socket, &QObject::deleteLater);
}

void RocksDaemon::processLoopbackHttpRequest(QTcpSocket *socket, const QByteArray &rawRequest) {
    const qsizetype headerEnd = rawRequest.indexOf("\r\n\r\n");
    const QList<QByteArray> headerLines = rawRequest.left(headerEnd).split('\n');
    const QByteArray body = rawRequest.mid(headerEnd + 4);

    const QList<QByteArray> reqLine = headerLines.isEmpty() ? QList<QByteArray>{} : headerLines.first().trimmed().split(' ');
    const QByteArray method = reqLine.size() > 0 ? reqLine[0] : QByteArray();
    const QByteArray path = reqLine.size() > 1 ? reqLine[1] : QByteArray();

    QByteArray authHeader;
    QByteArray hostHeader;
    QByteArray sessionHeader;
    QByteArray protoHeader;
    bool seenHost = false;
    bool seenOrigin = false;

    for (int i = 1; i < headerLines.size(); ++i) {
        const QByteArray line = headerLines[i].trimmed();
        const QByteArray low = line.toLower();
        if (low.startsWith("authorization:")) {
            authHeader = line.mid(14).trimmed();
        } else if (low.startsWith("host:")) {
            if (seenHost) {
                sendLoopbackHttpJson(socket, 400, "Bad Request", R"({"error":"duplicate_host"})");
                return;
            }
            seenHost = true;
            hostHeader = line.mid(5).trimmed();
        } else if (low.startsWith("origin:")) {
            seenOrigin = true;
        } else if (low.startsWith("mcp-session-id:")) {
            sessionHeader = line.mid(15).trimmed();
        } else if (low.startsWith("mcp-protocol-version:")) {
            protoHeader = line.mid(21).trimmed();
        }
    }

    const quint16 boundPort = m_loopbackHttpServer ? m_loopbackHttpServer->serverPort() : 0;
    if (!McpServer::isLoopbackHostHeader(hostHeader, boundPort)) {
        sendLoopbackHttpJson(socket, 403, "Forbidden", R"({"error":"invalid_host"})");
        return;
    }
    if (seenOrigin) {
        sendLoopbackHttpJson(socket, 403, "Forbidden", R"({"error":"browser_origin_forbidden"})");
        return;
    }

    if (method == "GET" && path == "/health") {
        const QJsonObject ok{{QStringLiteral("ok"), true}, {QStringLiteral("service"), m_identity.appId}};
        sendLoopbackHttpJson(socket, 200, "OK", QJsonDocument(ok).toJson(QJsonDocument::Compact));
        return;
    }

    const QByteArray expectedAuth = QByteArray("Bearer ") + m_loopbackToken.toUtf8();
    if (m_loopbackToken.isEmpty() || !FsUtil::constantTimeEquals(authHeader, expectedAuth)) {
        sendLoopbackHttpJson(socket, 401, "Unauthorized", R"({"error":"unauthorized"})");
        return;
    }

    if (method == "DELETE" && (path == "/mcp" || path == "/api/mcp")) {
        const QString sid = QString::fromUtf8(sessionHeader).trimmed();
        if (sid.isEmpty()) {
            sendLoopbackHttpJson(socket, 400, "Bad Request", R"({"error":"missing_mcp_session_id"})");
            return;
        }
        bool removed = false;
        {
            std::lock_guard<std::mutex> lock(m_sessionOwnersMutex);
            const auto it = m_mcpSessionOwners.find(sid);
            if (it != m_mcpSessionOwners.end() && it.value() == (QStringLiteral("session:") + sid)) {
                m_mcpSessionOwners.erase(it);
                m_terminatedMcpSessions.insert(sid);
                removed = true;
            }
        }
        if (!removed) {
            sendLoopbackHttpJson(socket, 404, "Not Found", R"({"error":"unknown_mcp_session"})");
            return;
        }
        sendLoopbackHttpJson(socket, 200, "OK", R"({"ok":true,"session_terminated":true})");
        return;
    }

    if (method != "POST" || (path != "/mcp" && path != "/api/mcp")) {
        sendLoopbackHttpJson(socket, 404, "Not Found", R"({"error":"not_found"})");
        return;
    }

    QJsonParseError err;
    const QJsonDocument doc = QJsonDocument::fromJson(body, &err);
    if (err.error != QJsonParseError::NoError || !doc.isObject()) {
        sendLoopbackHttpJson(socket, 400, "Bad Request", R"({"jsonrpc":"2.0","id":null,"error":{"code":-32700,"message":"parse_error"}})");
        return;
    }

    const QJsonObject req = doc.object();
    const PeerProvenance httpPeer = makeLoopbackHttpPeer();

    const bool hasId = req.contains(QStringLiteral("id"));
    QPointer<QTcpSocket> sockPtr(socket);
    const QString httpConnId = QStringLiteral("http:%1").arg(++m_httpConnectionSeq);
    auto httpStopSource = std::make_shared<std::stop_source>();
    connect(socket, &QTcpSocket::disconnected, this, [httpStopSource] {
        httpStopSource->request_stop();
    });

    dispatchMcpRpcAsync(
        req,
        httpPeer,
        [sockPtr, hasId, sessionHeader, protoHeader](const QJsonObject &resp) {
            if (!sockPtr || sockPtr->state() != QAbstractSocket::ConnectedState)
                return;
            if (!hasId || resp.isEmpty()) {
                sendLoopbackHttpJson(sockPtr, 202, "Accepted", "");
                return;
            }
            const QJsonObject resObj = resp.value(QStringLiteral("result")).toObject();
            const QByteArray outSess = resObj.value(QStringLiteral("sessionId")).toString().toUtf8();
            const QByteArray outProto = resObj.value(QStringLiteral("protocolVersion")).toString().toUtf8();
            sendLoopbackHttpJson(
                sockPtr,
                200,
                "OK",
                QJsonDocument(resp).toJson(QJsonDocument::Compact),
                outSess.isEmpty() ? sessionHeader : outSess,
                outProto.isEmpty() ? protoHeader : outProto);
        },
        {},
        QString::fromUtf8(protoHeader),
        QString::fromUtf8(sessionHeader),
        httpConnId,
        httpStopSource->get_token());
}

void RocksDaemon::sendLoopbackHttpJson(
    QTcpSocket *socket,
    int statusCode,
    const QByteArray &statusText,
    const QByteArray &body,
    const QByteArray &sessionHeader,
    const QByteArray &protocolVersionHeader,
    const QByteArray &extraHeaders
) {
    QByteArray resp;
    resp += "HTTP/1.1 " + QByteArray::number(statusCode) + " " + statusText + "\r\n";
    resp += "Content-Type: application/json; charset=utf-8\r\n";
    resp += "Cache-Control: no-store\r\n";
    if (!sessionHeader.isEmpty())
        resp += "Mcp-Session-Id: " + sessionHeader + "\r\n";
    if (!protocolVersionHeader.isEmpty())
        resp += "Mcp-Protocol-Version: " + protocolVersionHeader + "\r\n";
    if (!extraHeaders.isEmpty()) {
        resp += extraHeaders;
        if (!extraHeaders.endsWith("\r\n"))
            resp += "\r\n";
    }
    resp += "Content-Length: " + QByteArray::number(body.size()) + "\r\n";
    resp += "Connection: close\r\n\r\n";
    resp += body;
    socket->write(resp);
    socket->flush();
    socket->disconnectFromHost();
}

bool RocksDaemon::writeBezzAgentManifest(QString *errorOut) {
    if (m_options.agentsDir.trimmed().isEmpty())
        return false;
    AcpAgentManifest m;
    m.schema = QString::fromLatin1(kAcpAgentManifestSchemaV1);
    m.agentId = QStringLiteral("bezz");
    m.name = QStringLiteral("Bezz — Omarchy Rocks Curator");
    m.description = QStringLiteral("Native Omarchy Rocks AI VJ, media curator & crate manager over AF_UNIX ACP/MCP");
    m.version = m_identity.version;
    m.transport = QStringLiteral("unix");
    m.socketPath = m_acpSocketPath;
    m.url = QStringLiteral("unix://") + m_acpSocketPath;
    if (m_signer && m_signer->isValid())
        m.did = m_signer->signerDid();
    m.minAssuranceRung = 0;
    m.authRequired = false;
    m.capabilities = {
        QStringLiteral("acp.v2"),
        QStringLiteral("mcp.2025-11-25"),
        QStringLiteral("mcp.2026-07-28"),
        QStringLiteral("media.curation"),
        QStringLiteral("playlist.studio"),
        QStringLiteral("privacy.redaction"),
    };
    for (const QJsonValue &v : BezzController::mcpToolSpecs()) {
        const QJsonObject t = v.toObject();
        m.skills.append(QJsonObject{
            {QStringLiteral("id"), t.value(QStringLiteral("name")).toString()},
            {QStringLiteral("name"), t.value(QStringLiteral("name")).toString()},
            {QStringLiteral("description"), t.value(QStringLiteral("description")).toString()},
        });
    }
    m_bezzManifestPath = QDir(m_options.agentsDir).filePath(QStringLiteral("bezz.json"));
    return FsUtil::writeAtomicFile(m_bezzManifestPath, QJsonDocument(m.toManifestJson()).toJson(QJsonDocument::Indented), false, errorOut);
}

QJsonObject RocksDaemon::signedAgentCard() const {
    if (!m_signer || !m_signer->isValid())
        return {};
    return AgentsDirProjection::projectCombinedWellKnownCard(
        m_options.agentsDir,
        *m_signer,
        QStringLiteral("Omarchy Rocks — Bezz"),
        QStringLiteral("unix://") + m_acpSocketPath);
}

HealthV2Report RocksDaemon::healthReport() const {
    HealthV2Report rep;
    rep.service = m_identity.appId;
    rep.version = m_identity.version;
    rep.bootId = m_bootId;
    rep.epoch = 1;
    rep.activeContextId = m_options.activeContextId;
    rep.generatedAtIso = QDateTime::currentDateTimeUtc().toString(Qt::ISODate);

    const LockDirInspection lockState = PrivacyShieldLock::inspectLockDir(m_options.lockDir, false);
    rep.capabilities = QJsonObject{
        {QStringLiteral("sqlcipher"), SqliteStore::hasSqlCipherSupport()},
        {QStringLiteral("pqc_mldsa65"), m_signer ? m_signer->hasPqcCosigner() : false},
        {QStringLiteral("acp_v1_v2"), true},
        {QStringLiteral("dual_negotiation_mcp"), true},
        {QStringLiteral("runtime_grants"), true},
        {QStringLiteral("privacy_shield"), true},
    };
    rep.metrics = QJsonObject{
        {QStringLiteral("db_open"), m_store.isOpen()},
        {QStringLiteral("schema_version"), m_store.schemaVersion()},
        {QStringLiteral("active_shield_locks"), static_cast<int>(lockState.activeLocks.size())},
        {QStringLiteral("pending_gates"), static_cast<int>(m_pendingGates.size())},
        {QStringLiteral("acp_clients"), static_cast<int>(m_acpClients.size())},
    };
    if (!m_store.isOpen()) {
        rep.addDegradation(QStringLiteral("db_closed"), QStringLiteral("sqlite_store"), QStringLiteral("critical"), QStringLiteral("SqliteStore is not open"));
    }
    return rep;
}

} // namespace omarchy::daemon
