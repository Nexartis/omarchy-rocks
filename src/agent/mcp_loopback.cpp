#include "agent/mcp_loopback.h"

#include "omarchy_kit/core/fs_util.hpp"
#include "omarchy_kit/core/unix_json_rpc_transport.hpp"
#include "omarchy_kit/crypto/jcs_canonicalizer.hpp"
#include "omarchy_kit/crypto/pqc_primitives.hpp"
#include "platform/fs_util.h"

#include <QCoreApplication>
#include <QDir>
#include <QElapsedTimer>
#include <QFileInfo>
#include <QJsonDocument>
#include <QLocalSocket>
#include <QPointer>
#include <QSet>
#include <QTimer>

#include <algorithm>
#include <atomic>
#include <cerrno>
#include <iostream>
#include <memory>
#include <optional>
#include <unistd.h>

using namespace OmarchyKit::AgentMesh;

namespace {

thread_local QString g_currentApprovedChallengeId;

bool isReadOnlyBezzTool(const QString &name) {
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
    return kReadOnly.contains(name);
}

bool isSensitiveReadBezzTool(const QString &name) {
    return name == QLatin1String("bezz_search_library")
           || name == QLatin1String("bezz_vault_list")
           || name == QLatin1String("bezz_vault_transfers")
           || name == QLatin1String("bezz_playlist_link_status");
}

bool isOpenWorldBezzTool(const QString &name) {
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
    return kOpenWorld.contains(name);
}

QJsonObject formatAsyncPayload(const QJsonObject &payload, bool isError) {
    return QJsonObject{
        {QStringLiteral("content"),
         QJsonArray{QJsonObject{
             {QStringLiteral("type"), QStringLiteral("text")},
             {QStringLiteral("text"), QString::fromUtf8(QJsonDocument(payload).toJson(QJsonDocument::Compact))},
         }}},
        {QStringLiteral("isError"), isError},
    };
}

} // namespace

McpLoopbackServer::McpLoopbackServer(const AppIdentity &identity, const QString &stateDir,
                                     const QString &dataDir, QObject *parent)
    : QObject(parent),
      m_identity(identity),
      m_stateDir(stateDir.isEmpty() ? omarchy::fs::xdgStateDir(identity.appId) : stateDir),
      m_dataDir(dataDir.isEmpty() ? omarchy::fs::xdgDataDir(identity.appId) : dataDir),
      m_server(identity.toKitIdentity(), nullptr, nullptr, this) {}

McpLoopbackServer::~McpLoopbackServer() {
    stop();
}

void McpLoopbackServer::setStore(SqliteStore *store) {
    m_server.setStore(store);
}

void McpLoopbackServer::setActionGate(ActionGate *gate) {
    m_gate = gate;
    m_server.setActionGate(gate);
}

void McpLoopbackServer::setAsyncToolHandler(AsyncToolHandler handler) {
    m_handler = std::move(handler);
}

void McpLoopbackServer::handleJsonRpcAsync(
    const QJsonObject &request,
    const McpRequestContext &ctx,
    std::function<void(const QJsonObject &resp)> respond,
    std::function<void(const QString &method, const QJsonObject &params)> notify
) {
    const ScopedApprovedChallengeId challengeScope(
        extractApprovedChallengeId(request.value(QStringLiteral("params")).toObject()));
    m_server.handleJsonRpcAsync(request, ctx, std::move(respond), std::move(notify));
}

void McpLoopbackServer::setTools(const QJsonArray &toolSpecs) {
    QPointer<McpLoopbackServer> self(this);
    QPointer<McpServer> serverGuard(&m_server);

    for (const QJsonValue &val : toolSpecs) {
        const QJsonObject obj = val.toObject();
        const QString name = obj.value(QStringLiteral("name")).toString().trimmed();
        if (name.isEmpty())
            continue;

        McpToolSpec spec;
        spec.name = name;
        spec.description = obj.value(QStringLiteral("description")).toString();
        spec.inputSchema = obj.value(QStringLiteral("inputSchema")).toObject();
        spec.readOnlyHint = isReadOnlyBezzTool(name);
        spec.sensitiveReadHint = isSensitiveReadBezzTool(name);
        spec.openWorldHint = isOpenWorldBezzTool(name);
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
            m_server.registerTool(spec, [self](const QString &toolName, const QJsonObject &arguments, const McpRequestContext &ctx) -> McpToolOutcome {
                if (!self) {
                    return McpServer::makeCompleted({{QStringLiteral("ok"), false}, {QStringLiteral("error"), QStringLiteral("server_destroyed")}}, true);
                }
                QJsonObject effectiveArgs = arguments;
                if (arguments.value(QStringLiteral("title")).toString().trimmed().isEmpty()
                    && !arguments.value(QStringLiteral("items")).toArray().isEmpty()) {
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
                        emit self->elicitationTriggered(el.elicitation.toJson());
                        return el;
                    }
                    effectiveArgs.insert(QStringLiteral("title"), acceptedTitle);
                }
                if (!self->m_handler) {
                    return McpServer::makeCompleted({{QStringLiteral("ok"), false}, {QStringLiteral("error"), QStringLiteral("no_handler")}}, true);
                }
                std::optional<QJsonObject> syncResult;
                self->m_handler(toolName, effectiveArgs, [&syncResult](const QJsonObject &res) {
                    syncResult = res;
                });
                if (!syncResult.has_value()) {
                    return McpServer::makeCompleted({{QStringLiteral("ok"), false}, {QStringLiteral("error"), QStringLiteral("sync_tool_incomplete")}}, true);
                }
                return McpServer::makeCompleted(*syncResult, !syncResult->value(QStringLiteral("ok")).toBool(true));
            });
            continue;
        }

        // All other Bezz tools execute via OmarchyKit::AgentMesh::McpServer::registerAsyncTool
        // so async I/O resolves through continuation callbacks with ZERO nested QEventLoop::exec().
        m_server.registerAsyncTool(
            spec,
            [self, serverGuard, toolName = name](
                const QJsonObject &arguments,
                const McpRequestContext &ctx,
                std::stop_token stopToken,
                std::function<void(const QJsonObject &result)> complete
            ) {
                if (stopToken.stop_requested() || !serverGuard)
                    return;
                if (!self) {
                    complete(formatAsyncPayload({{QStringLiteral("ok"), false}, {QStringLiteral("error"), QStringLiteral("server_destroyed")}}, true));
                    return;
                }
                if (toolName == QLatin1String("bezz_merge_playlists") && arguments.value(QStringLiteral("removeSource")).toBool(false)) {
                    if (!self->m_gate) {
                        complete(formatAsyncPayload({
                            {QStringLiteral("ok"), false},
                            {QStringLiteral("error"), QStringLiteral("exception_gate_unavailable")},
                            {QStringLiteral("a2a_task_state"), QStringLiteral("TASK_STATE_AUTH_REQUIRED")},
                        }, true));
                        return;
                    }
                    const GateVerdict spoof = McpLoopbackServer::checkExceptionGateWithMetaChallenge(
                        *self->m_gate, toolName, arguments, ctx.provenance, /*destructive=*/true);
                    if (!spoof.allowed) {
                        GateChallengeRequest chReq;
                        chReq.tier = GateTier::ExceptionGate;
                        chReq.actionKind = toolName;
                        chReq.riskClass = QStringLiteral("destructive");
                        chReq.contextId = QStringLiteral("personal");
                        chReq.scope = QStringLiteral("mcp.tool:") + toolName;
                        chReq.summary = QStringLiteral("Trusted UI approval required for destructive merge");
                        chReq.payload = arguments;
                        chReq.originApp = self->m_identity.appId;
                        chReq.targetApp = self->m_identity.appId;
                        const GateChallenge ch = self->m_gate->createChallenge(chReq);
                        emit self->exceptionGateTriggered(ch.challengeId, toolName, arguments);
                        complete(formatAsyncPayload({
                            {QStringLiteral("ok"), false},
                            {QStringLiteral("error"), QStringLiteral("exception_gate_required")},
                            {QStringLiteral("challenge_id"), ch.challengeId},
                            {QStringLiteral("a2a_task_state"), QStringLiteral("TASK_STATE_AUTH_REQUIRED")},
                        }, true));
                        return;
                    }
                }

                if (toolName == QLatin1String("bezz_publish_playlist")
                    && arguments.value(QStringLiteral("elicitUrl")).toBool(false)) {
                    McpToolOutcome el = McpServer::makeUrlElicitation(
                        QStringLiteral("Complete Omarchy Rocks Community Hub sign-in to publish playlists"),
                        QStringLiteral("https://omarchyrocks.com/enroll"));
                    const QJsonObject elJson = el.elicitation.toJson();
                    emit self->elicitationTriggered(elJson);
                    complete(QJsonObject{
                        {QStringLiteral("content"), QJsonArray{}},
                        {QStringLiteral("isError"), false},
                        {QStringLiteral("resultType"), QStringLiteral("input_required")},
                        {QStringLiteral("_meta"),
                         QJsonObject{{QString::fromLatin1(kMcpMetaPendingElicitations), QJsonArray{elJson}}}},
                    });
                    return;
                }

                if (!self->m_handler) {
                    complete(formatAsyncPayload({{QStringLiteral("ok"), false}, {QStringLiteral("error"), QStringLiteral("no_handler")}}, true));
                    return;
                }

                struct AsyncCallState {
                    std::atomic<bool> settled{false};
                    std::function<void(const QJsonObject &)> complete;
                };
                auto state = std::make_shared<AsyncCallState>();
                state->complete = std::move(complete);
                QPointer<QTimer> timeoutTimer = new QTimer(serverGuard.data());
                timeoutTimer->setSingleShot(true);
                QObject::connect(timeoutTimer, &QTimer::timeout, serverGuard.data(), [state, serverGuard, stopToken, timeoutTimer]() {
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
                self->m_handler(toolName, arguments, [state, serverGuard, stopToken, timeoutTimer](const QJsonObject &res) {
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

bool McpLoopbackServer::start() {
    // Only RocksDaemon supplies caller-bound taint and approval ownership.
    // A raw Kit HTTP listener cannot safely take over when the daemon is down.
    return false;
}

void McpLoopbackServer::stop() {
    m_server.stopLoopbackHttp();
}

McpLoopbackServer::ScopedApprovedChallengeId::ScopedApprovedChallengeId(const QString &challengeId)
    : m_previous(g_currentApprovedChallengeId) {
    g_currentApprovedChallengeId = challengeId.trimmed();
}

McpLoopbackServer::ScopedApprovedChallengeId::~ScopedApprovedChallengeId() {
    g_currentApprovedChallengeId = m_previous;
}

QString McpLoopbackServer::currentApprovedChallengeId() {
    return g_currentApprovedChallengeId;
}

QString McpLoopbackServer::extractApprovedChallengeId(const QJsonObject &params) {
    const QJsonObject meta = params.value(QStringLiteral("_meta")).toObject();
    QString cid = meta.value(QStringLiteral("io.omarchy/exceptionGateChallengeId")).toString().trimmed();
    if (cid.isEmpty())
        cid = meta.value(QStringLiteral("challengeId")).toString().trimmed();
    return cid;
}

QString McpLoopbackServer::computeExceptionGateProposalDigest(
    const QString &challengeId,
    const QString &toolName,
    const QJsonObject &args,
    bool destructive
) {
    const QString cleanCid = challengeId.trimmed();
    if (cleanCid.isEmpty())
        return {};
    const QJsonObject proposalObj{
        {QStringLiteral("challenge_id"), cleanCid},
        {QStringLiteral("tier"), gateTierToString(GateTier::ExceptionGate)},
        {QStringLiteral("action_kind"), toolName.trimmed()},
        {QStringLiteral("risk_class"), destructive ? QStringLiteral("destructive") : QStringLiteral("egress")},
        {QStringLiteral("context_id"), QStringLiteral("personal")},
        {QStringLiteral("scope"), QStringLiteral("mcp.tool:") + toolName.trimmed()},
        {QStringLiteral("payload"), args},
    };
    const auto canon = OmarchyKit::Crypto::JcsCanonicalizer::canonicalize(QJsonValue(proposalObj));
    return canon.has_value() ? OmarchyKit::Crypto::sha256Hex(*canon) : QString();
}

GateVerdict McpLoopbackServer::checkExceptionGateWithMetaChallenge(
    ActionGate &gate,
    const QString &toolName,
    const QJsonObject &args,
    const OmarchyKit::Core::PeerProvenance &provenance,
    bool destructive,
    const QString &approvedChallengeId
) {
    const QString cleanCid = approvedChallengeId.trimmed().isEmpty()
                                 ? currentApprovedChallengeId()
                                 : approvedChallengeId.trimmed();
    const QString expectedDigest = cleanCid.isEmpty()
                                       ? QString()
                                       : computeExceptionGateProposalDigest(cleanCid, toolName, args, destructive);
    return gate.checkMcpToolCallSpoofGuard(
        GateTier::ExceptionGate,
        toolName,
        args,
        provenance,
        cleanCid,
        expectedDigest);
}

bool McpLoopbackServer::hasRestrictedAttenuationEnv(const AppIdentity &identity) {
    return !qEnvironmentVariable("OMARCHY_RUNTIME_GRANT").trimmed().isEmpty()
           || !qEnvironmentVariable("HERDR_PANE_ID").trimmed().isEmpty()
           || !qEnvironmentVariable("HERDR_SOCKET_PATH").trimmed().isEmpty()
           || identity.readEnv(QStringLiteral("REQUIRE_RUNTIME_GRANT"),
                               {QStringLiteral("REQUIRE_RUNTIME_GRANT")}) == QLatin1String("1");
}

namespace {

bool readBoundedStdinLine(QByteArray &stdinBuf, qsizetype maxBytes, QByteArray *lineOut, bool *oversizedOut) {
    *oversizedOut = false;
    lineOut->clear();
    for (;;) {
        const qsizetype nl = stdinBuf.indexOf('\n');
        if (nl >= 0) {
            if (nl > maxBytes) {
                *oversizedOut = true;
                return false;
            }
            *lineOut = stdinBuf.left(nl).trimmed();
            stdinBuf.remove(0, nl + 1);
            return true;
        }
        if (stdinBuf.size() > maxBytes) {
            *oversizedOut = true;
            return false;
        }
        char chunk[8192];
        const qsizetype remaining = (maxBytes + 1) - stdinBuf.size();
        const size_t toRead = static_cast<size_t>(std::min<qsizetype>(sizeof(chunk), remaining));
        const ssize_t n = ::read(STDIN_FILENO, chunk, toRead);
        if (n < 0) {
            if (errno == EINTR)
                continue;
            return false;
        }
        if (n == 0) {
            if (stdinBuf.isEmpty())
                return false;
            if (stdinBuf.size() > maxBytes) {
                *oversizedOut = true;
                return false;
            }
            *lineOut = stdinBuf.trimmed();
            stdinBuf.clear();
            return true;
        }
        stdinBuf.append(chunk, static_cast<qsizetype>(n));
    }
}

void writeStdoutJson(const QJsonObject &obj) {
    std::cout << QJsonDocument(obj).toJson(QJsonDocument::Compact).toStdString() << '\n' << std::flush;
}

} // namespace

int McpLoopbackServer::runVerifiedSocketStdioBridge(QLocalSocket &sock) {
    constexpr qsizetype kMaxFrameBytes = OmarchyKit::Core::kDefaultMaxJsonRpcFrameBytes;
    constexpr int kResponseTimeoutMs = 20000;

    QString currentSessionId;
    QString currentProtocolVersion = qEnvironmentVariable("MCP_PROTOCOL_VERSION").trimmed();

    QByteArray stdinBuf;
    QByteArray raw;
    bool stdinOversized = false;
    QByteArray readBuf;
    while (readBoundedStdinLine(stdinBuf, kMaxFrameBytes, &raw, &stdinOversized)) {
        if (raw.isEmpty())
            continue;
        QJsonParseError err {};
        const QJsonDocument doc = QJsonDocument::fromJson(raw, &err);
        if (err.error != QJsonParseError::NoError || !doc.isObject()) {
            writeStdoutJson(OmarchyKit::Core::makeJsonRpcError(
                QJsonValue::Null,
                OmarchyKit::Core::kJsonRpcParseError,
                QStringLiteral("invalid JSON-RPC frame")));
            continue;
        }

        QJsonObject reqObj = doc.object();
        const bool hasId = reqObj.contains(QStringLiteral("id"));
        const QJsonValue expectedId = hasId ? reqObj.value(QStringLiteral("id")) : QJsonValue::Undefined;
        if (hasId && !(expectedId.isString() || expectedId.isDouble() || expectedId.isNull())) {
            writeStdoutJson(OmarchyKit::Core::makeJsonRpcError(
                QJsonValue::Null,
                OmarchyKit::Core::kJsonRpcInvalidRequest,
                QStringLiteral("invalid request id type")));
            continue;
        }

        const QString grantToken = qEnvironmentVariable("OMARCHY_RUNTIME_GRANT").trimmed();
        if (!grantToken.isEmpty() || !currentSessionId.isEmpty() || !currentProtocolVersion.isEmpty()) {
            QJsonObject params = reqObj.value(QStringLiteral("params")).toObject();
            QJsonObject meta = params.value(QStringLiteral("_meta")).toObject();
            if (!grantToken.isEmpty()) {
                const QJsonDocument gDoc = QJsonDocument::fromJson(grantToken.toUtf8());
                if (gDoc.isObject())
                    meta.insert(QStringLiteral("omarchy.dev/runtimeGrant"), gDoc.object());
                else
                    meta.insert(QStringLiteral("omarchy.dev/runtimeGrant"), grantToken);
            }
            if (!currentSessionId.isEmpty() && !meta.contains(QStringLiteral("sessionId")))
                meta.insert(QStringLiteral("sessionId"), currentSessionId);
            if (!currentProtocolVersion.isEmpty()
                && !meta.contains(QString::fromLatin1(kMcpMetaProtocolVersion))
                && !meta.contains(QStringLiteral("Mcp-Protocol-Version"))) {
                meta.insert(QString::fromLatin1(kMcpMetaProtocolVersion), currentProtocolVersion);
            }
            params.insert(QStringLiteral("_meta"), meta);
            reqObj.insert(QStringLiteral("params"), params);
        }

        const bool expectResponse = hasId;
        if (sock.state() != QLocalSocket::ConnectedState) {
            if (expectResponse) {
                writeStdoutJson(OmarchyKit::Core::makeJsonRpcError(
                    expectedId,
                    -32000,
                    QStringLiteral("mcp_socket_disconnected")));
            }
            return 1;
        }

        sock.write(QJsonDocument(reqObj).toJson(QJsonDocument::Compact) + '\n');
        sock.flush();
        if (!expectResponse)
            continue;

        bool matched = false;
        bool frameOverflow = false;
        QElapsedTimer waitTimer;
        waitTimer.start();

        auto appendBoundedSocketBytes = [&](bool *overflowOut) -> bool {
            const qint64 avail = sock.bytesAvailable();
            if (avail <= 0)
                return false;
            const qsizetype remaining = (kMaxFrameBytes + 1) - readBuf.size();
            if (remaining <= 0) {
                *overflowOut = true;
                return false;
            }
            const qsizetype toRead = std::min<qsizetype>(static_cast<qsizetype>(avail), remaining);
            const QByteArray chunk = sock.read(toRead);
            if (chunk.isEmpty())
                return false;
            readBuf.append(chunk);
            if (readBuf.size() > kMaxFrameBytes && !readBuf.contains('\n')) {
                *overflowOut = true;
                return false;
            }
            return true;
        };

        while (!matched && !frameOverflow) {
            while (true) {
                const qsizetype nl = readBuf.indexOf('\n');
                if (nl < 0) {
                    if (readBuf.size() > kMaxFrameBytes)
                        frameOverflow = true;
                    break;
                }
                if (nl > kMaxFrameBytes) {
                    frameOverflow = true;
                    break;
                }
                const QByteArray resp = readBuf.left(nl).trimmed();
                readBuf.remove(0, nl + 1);
                if (resp.isEmpty())
                    continue;

                const QJsonDocument respDoc = QJsonDocument::fromJson(resp);
                if (!respDoc.isObject())
                    continue;

                // Only forward validated JSON-RPC objects (matching responses and intermediate notifications/*).
                const QJsonObject respObj = respDoc.object();
                writeStdoutJson(respObj);

                const bool hasRespId = respObj.contains(QStringLiteral("id"));
                const bool idMatches = hasRespId && (respObj.value(QStringLiteral("id")) == expectedId);
                const bool isErrorWithNullId =
                    respObj.contains(QStringLiteral("error"))
                    && (!hasRespId || respObj.value(QStringLiteral("id")).isNull());
                const bool isMatchingResponse =
                    (idMatches && (respObj.contains(QStringLiteral("result")) || respObj.contains(QStringLiteral("error"))))
                    || isErrorWithNullId;
                if (!isMatchingResponse)
                    continue;

                const QJsonObject resObj = respObj.value(QStringLiteral("result")).toObject();
                const QString newProto = resObj.value(QStringLiteral("protocolVersion")).toString().trimmed();
                const QString newSid = resObj.value(QStringLiteral("sessionId")).toString().trimmed();
                if (!newProto.isEmpty()) {
                    currentProtocolVersion = newProto;
                    if (currentProtocolVersion == QLatin1String(kMcpVersion2026) && newSid.isEmpty())
                        currentSessionId.clear();
                }
                if (!newSid.isEmpty())
                    currentSessionId = newSid;
                matched = true;
                break;
            }
            if (matched || frameOverflow)
                break;
            if (sock.bytesAvailable() > 0) {
                (void)appendBoundedSocketBytes(&frameOverflow);
                continue;
            }
            const int remainingMs = kResponseTimeoutMs - static_cast<int>(waitTimer.elapsed());
            if (remainingMs <= 0 || sock.state() != QLocalSocket::ConnectedState)
                break;
            if (!sock.waitForReadyRead(remainingMs)) {
                if (sock.bytesAvailable() > 0) {
                    (void)appendBoundedSocketBytes(&frameOverflow);
                    continue;
                }
                break;
            }
            (void)appendBoundedSocketBytes(&frameOverflow);
        }

        if (frameOverflow) {
            writeStdoutJson(OmarchyKit::Core::makeJsonRpcError(
                expectedId,
                -32000,
                QStringLiteral("mcp_socket_frame_too_large")));
            return 1;
        }
        if (!matched) {
            writeStdoutJson(OmarchyKit::Core::makeJsonRpcError(
                expectedId,
                -32000,
                QStringLiteral("mcp_socket_disconnected_or_timed_out")));
            return 1;
        }
    }

    if (stdinOversized) {
        writeStdoutJson(OmarchyKit::Core::makeJsonRpcError(
            QJsonValue::Null,
            OmarchyKit::Core::kJsonRpcInvalidRequest,
            QStringLiteral("frame exceeds maximum size")));
        return 1;
    }
    return 0;
}

int McpLoopbackServer::runStdioBridge(const AppIdentity &identity) {
    const QString envRt = identity.readEnv(QStringLiteral("RUNTIME_DIR"));
    const QString runtimeDir = envRt.isEmpty() ? OmarchyKit::Core::FsUtil::xdgRuntimeDir(identity.appId) : envRt;
    const QString envSock = identity.readEnv(QStringLiteral("MCP_SOCK"));
    const QString sockPath = envSock.isEmpty() ? (runtimeDir + QStringLiteral("/mcp.sock")) : envSock;

    QLocalSocket sock;
    bool sockExists = false;
    QString sockErr;
    if (omarchy::fs::connectVerifiedLocalSocket(sock, sockPath, 1500, &sockExists, &sockErr))
        return runVerifiedSocketStdioBridge(sock);

    if (sockExists) {
        std::cerr << "omarchy-rocks --mcp-bridge: failed to verify/connect mcp socket: " << sockErr.toStdString() << '\n';
        return 1;
    }
    if (hasRestrictedAttenuationEnv(identity)) {
        std::cerr << "omarchy-rocks --mcp-bridge: refusing HTTP fallback while OMARCHY_RUNTIME_GRANT, HERDR_*, or REQUIRE_RUNTIME_GRANT=1 is set without mcp.sock\n";
        return 1;
    }

    return McpServer::runStdioBridge(identity.toKitIdentity());
}
