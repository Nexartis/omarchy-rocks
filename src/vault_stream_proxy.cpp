#include "vault_stream_proxy.h"

#include <QHostAddress>
#include <QHostInfo>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QNetworkReply>
#include <QNetworkRequest>
#include <QRandomGenerator>
#include <QRegularExpression>
#include <QTcpSocket>
#include <QTimer>
#include <QUrlQuery>

#include <omarchy_kit/agent_mesh/privacy_shield_lock.hpp>
#include <openssl/crypto.h>
#include <openssl/evp.h>

#include <algorithm>
#include <limits>
#include <memory>

#include "hls_live_edge_proxy.h"
#include "ocme_directory_client.h"
#include "platform/fs_util.h"

namespace {

constexpr int kMaxRequestBytes = 16 * 1024;
constexpr int kSocketIdleTimeoutMs = 10000;
constexpr int kUpstreamTimeoutMs = 10000;
constexpr int kMaxConcurrentSockets = 16;
constexpr int kMaxRegisteredSlots = 16;
constexpr qint64 kMaxProofJsonBytes = 64 * 1024;
constexpr qint64 kMaxTotalChunks = 65536;
constexpr const char *kProxyUserAgent = "OmarchyRocks/2.4.1 (Omarchy Linux; +https://omarchyrocks.com)";

QByteArray generateTokenHex() {
    QByteArray raw(32, Qt::Uninitialized);
    QRandomGenerator *rng = QRandomGenerator::system();
    for (int i = 0; i < raw.size(); i += 4) {
        const quint32 v = rng->generate();
        raw[i] = static_cast<char>((v >> 24) & 0xFF);
        raw[i + 1] = static_cast<char>((v >> 16) & 0xFF);
        raw[i + 2] = static_cast<char>((v >> 8) & 0xFF);
        raw[i + 3] = static_cast<char>(v & 0xFF);
    }
    return raw.toHex();
}

void secureZeroByteArray(QByteArray &buf) {
    if (!buf.isEmpty()) {
        OPENSSL_cleanse(buf.data(), static_cast<size_t>(buf.size()));
    }
    buf.clear();
}

void secureZeroString(QString &str) {
    if (!str.isEmpty()) {
        OPENSSL_cleanse(str.data(), static_cast<size_t>(str.size()) * sizeof(QChar));
    }
    str.clear();
}

bool isLowerHex64(const QString &s) {
    if (s.size() != 64)
        return false;
    for (QChar ch : s) {
        const ushort u = ch.unicode();
        const bool ok = (u >= '0' && u <= '9') || (u >= 'a' && u <= 'f');
        if (!ok)
            return false;
    }
    return true;
}

bool isSafeMimeType(const QByteArray &mime) {
    if (mime.isEmpty() || mime.contains('\n') || mime.contains('\r') || mime.contains('\0'))
        return false;
    static const QRegularExpression re(
        QStringLiteral("\\A[A-Za-z0-9!#$&^_.+-]{1,64}/[A-Za-z0-9!#$&^_.+-]{1,64}\\z"));
    return re.match(QString::fromLatin1(mime)).hasMatch();
}

bool isStrictLoopbackHostHeader(const QString &hostHeader, quint16 expectedPort) {
    const QString h = hostHeader.trimmed().toLower();
    if (h.isEmpty() || expectedPort == 0)
        return false;
    return h == QStringLiteral("127.0.0.1:%1").arg(expectedPort)
           || h == QStringLiteral("localhost:%1").arg(expectedPort)
           || h == QStringLiteral("[::1]:%1").arg(expectedPort);
}

QUrl buildChildUrl(const QUrl &baseUrl, const QString &suffixPath, const QUrlQuery &query = QUrlQuery()) {
    QUrl out = baseUrl;
    QString path = out.path();
    while (path.endsWith(QLatin1Char('/')))
        path.chop(1);
    path.append(suffixPath);
    out.setPath(path);
    out.setQuery(query);
    out.setFragment(QString());
    return out;
}

} // namespace

struct VaultStreamProxy::StreamTransfer {
    ~StreamTransfer() {
        secureZeroByteArray(chunkBytes);
        proofBytes.clear();
    }
    QPointer<QTcpSocket> socket;
    QString slotId;
    quint64 slotRevision = 0;
    quint64 proxyGeneration = 0;
    qint64 currentAbsOffset = 0;
    qint64 endAbsInclusive = 0;
    qint64 rangeStart = 0;
    qint64 rangeEnd = 0;
    qint64 totalPayloadLen = 0;
    bool isPartial = false;
    bool headersSent = false;
    bool waitingBackpressure = false;
    bool failed = false;
    bool finished = false;

    qint64 inFlightChunkIndex = -1;
    QPointer<QNetworkReply> chunkReply;
    QPointer<QNetworkReply> proofReply;
    QPointer<QTimer> stallTimer;
    QByteArray chunkBytes;
    QByteArray proofBytes;
    bool chunkDone = false;
    bool proofDone = false;
    bool chunkOk = false;
    bool proofOk = false;
};

VaultStreamProxy::VaultStreamProxy(QObject *parent)
    : QObject(parent),
      m_token(generateTokenHex()) {
    connect(&m_server, &QTcpServer::newConnection, this, &VaultStreamProxy::handleNewConnection);
}

VaultStreamProxy::~VaultStreamProxy() {
    stop();
    secureZeroByteArray(m_token);
}

void VaultStreamProxy::setTransferStallTimeoutMs(int timeoutMs) {
    m_transferStallTimeoutMs = std::clamp(timeoutMs, 50, 120000);
}

void VaultStreamProxy::cleanseSpec(StreamSpec &spec) {
    secureZeroByteArray(spec.dek32);
    secureZeroString(spec.vaultGrant);
}

qint64 VaultStreamProxy::expectedPlaintextChunkSize(const StreamSpec &spec, qint64 chunkIndex) {
    if (chunkIndex < 0 || chunkIndex >= spec.totalChunks)
        return -1;
    const qint64 offset = chunkIndex * spec.chunkSizeBytes;
    const qint64 remaining = spec.plaintextTotalBytes - offset;
    if (remaining <= 0)
        return -1;
    return std::min(spec.chunkSizeBytes, remaining);
}

bool VaultStreamProxy::ensureStarted() {
    if (m_server.isListening())
        return true;
    return m_server.listen(QHostAddress::LocalHost, 0);
}

void VaultStreamProxy::stop() {
    purgeAllSensitiveState();
    if (m_server.isListening())
        m_server.close();
}

bool VaultStreamProxy::isRunning() const {
    return m_server.isListening();
}

quint16 VaultStreamProxy::port() const {
    return m_server.serverPort();
}

void VaultStreamProxy::setPrivacyLockDir(const QString &lockDir) {
    m_privacyLockDir = lockDir;
    if (isPrivacyShieldActive())
        purgeAllSensitiveState();
}

bool VaultStreamProxy::isPrivacyShieldActive() const {
    const QString lockDir = m_privacyLockDir.isEmpty()
                                ? OmarchyKit::AgentMesh::PrivacyShieldLock::defaultLockDir()
                                : m_privacyLockDir;
    const auto insp = OmarchyKit::AgentMesh::PrivacyShieldLock::inspectLockDir(lockDir, /*unlinkStale=*/false);
    // Fail-closed: if lock dir is unreadable/invalid OR any active lock requests local_only, deny egress.
    if (insp.dirInvalidOrUnreadable)
        return true;
    for (const auto &lk : insp.activeLocks) {
        if (OmarchyKit::Core::parsePrivacyTier(lk.tier) == OmarchyKit::Core::PrivacyTier::LocalOnly)
            return true;
    }
    return false;
}

void VaultStreamProxy::purgeAllSensitiveState() {
    purgeSensitiveStateInternal(nullptr);
}

void VaultStreamProxy::purgeSensitiveStateInternal(QTcpSocket *excludeSocket) {
    ++m_generation;
    const QList<QNetworkReply *> replies = m_activeReplies.values();
    m_activeReplies.clear();
    for (QNetworkReply *reply : replies) {
        if (reply) {
            reply->disconnect(this);
            reply->abort();
            reply->deleteLater();
        }
    }
    const QList<QTcpSocket *> sockets = m_activeSockets.values();
    for (QTcpSocket *sock : sockets) {
        if (sock && sock != excludeSocket) {
            m_activeSockets.remove(sock);
            sock->disconnect(this);
            sock->abort();
            sock->deleteLater();
        }
    }
    clearCacheSecure();
    for (auto it = m_slots.begin(); it != m_slots.end(); ++it) {
        cleanseSpec(it->spec);
    }
    m_slots.clear();
    m_slotOrder.clear();
    emit privacyPurged();
}

bool VaultStreamProxy::isValidSlotId(const QString &slotId) {
    if (slotId.isEmpty() || slotId.size() > 64 || slotId.contains(QLatin1Char('\n'))
        || slotId.contains(QLatin1Char('\r')) || slotId.contains(QChar('\0')))
        return false;
    if (slotId == QLatin1String(".") || slotId == QLatin1String("..") || slotId.contains(QLatin1String("..")))
        return false;
    static const QRegularExpression re(QStringLiteral("\\A[A-Za-z0-9._-]{1,64}\\z"));
    return re.match(slotId).hasMatch();
}

bool VaultStreamProxy::isAllowedResolvedAddress(const QHostAddress &addr, bool allowLoopback) {
    if (addr.isNull())
        return false;
    bool ok4 = false;
    const quint32 ip4 = addr.toIPv4Address(&ok4);
    const QHostAddress normalized = ok4 ? QHostAddress(ip4) : addr;
    if (normalized.isLoopback())
        return allowLoopback;
    return OcmeDirectoryClient::isGlobalIpAddress(normalized);
}

bool VaultStreamProxy::isAllowedResolvedUpstreamUrl(const QUrl &url, bool allowLoopback, QString *errorOut) {
    auto fail = [errorOut](const QString &msg) {
        if (errorOut)
            *errorOut = msg;
        return false;
    };
    if (!HlsLiveEdgeProxy::isAllowedUpstreamUrl(url, allowLoopback))
        return fail(QStringLiteral("upstream_url_rejected"));

    QString host = url.host().trimmed().toLower();
    while (host.endsWith(QLatin1Char('.')))
        host.chop(1);
    if (host.startsWith(QLatin1Char('[')) && host.endsWith(QLatin1Char(']')) && host.size() > 2)
        host = host.mid(1, host.size() - 2);
    if (host.isEmpty())
        return fail(QStringLiteral("empty_upstream_host"));

    if (host == QLatin1String("localhost"))
        return allowLoopback ? true : fail(QStringLiteral("loopback_forbidden"));

    QHostAddress literalIp;
    if (literalIp.setAddress(host)) {
        return isAllowedResolvedAddress(literalIp, allowLoopback)
                   ? true
                   : fail(QStringLiteral("non_global_literal_ip"));
    }

    const QHostInfo info = QHostInfo::fromName(host);
    if (info.error() != QHostInfo::NoError || info.addresses().isEmpty())
        return fail(QStringLiteral("dns_resolution_failed"));
    for (const QHostAddress &resolved : info.addresses()) {
        if (!isAllowedResolvedAddress(resolved, allowLoopback))
            return fail(QStringLiteral("dns_rebind_non_global_ip"));
    }
    return true;
}

bool VaultStreamProxy::isVaultProxyUrl(const QUrl &url) {
    if (!url.isValid() || url.scheme().toLower() != QLatin1String("http"))
        return false;
    const QString host = url.host().toLower();
    if (host != QLatin1String("127.0.0.1") && host != QLatin1String("localhost") && host != QLatin1String("::1"))
        return false;
    return url.path().startsWith(QLatin1String("/vault/"));
}

bool VaultStreamProxy::isValidSpec(const StreamSpec &spec, QString *errorOut) {
    auto fail = [errorOut](const QString &msg) {
        if (errorOut)
            *errorOut = msg;
        return false;
    };
    if (!isValidSlotId(spec.slotId))
        return fail(QStringLiteral("invalid_slot_id"));
    if (!HlsLiveEdgeProxy::isAllowedUpstreamUrl(spec.bundleBaseUrl, spec.allowLoopback))
        return fail(QStringLiteral("invalid_bundle_base_url"));
    if (spec.bundleBaseUrl.hasQuery() || spec.bundleBaseUrl.hasFragment())
        return fail(QStringLiteral("bundle_base_url_has_query_or_fragment"));
    if (!OmarchyKit::Crypto::VaultBundleCrypto::isValidBundleId(spec.bundleId))
        return fail(QStringLiteral("invalid_bundle_id"));
    if (spec.domainId.trimmed().isEmpty() || spec.domainId.size() > 256 || spec.domainId.contains(QChar('\0')))
        return fail(QStringLiteral("invalid_domain_id"));
    if (spec.vaultGrant.trimmed().isEmpty() || spec.vaultGrant.size() > 4096
        || spec.vaultGrant.contains(QLatin1Char('\r')) || spec.vaultGrant.contains(QLatin1Char('\n'))
        || spec.vaultGrant.contains(QChar('\0')))
        return fail(QStringLiteral("invalid_vault_grant"));
    if (spec.dek32.size() != OmarchyKit::Crypto::kVaultDekBytes)
        return fail(QStringLiteral("invalid_dek_size"));
    if (!isLowerHex64(spec.manifestSha256))
        return fail(QStringLiteral("invalid_manifest_sha256"));
    if (!isLowerHex64(spec.ciphertextMerkleSha256))
        return fail(QStringLiteral("invalid_merkle_root"));
    if (spec.chunkSizeBytes < OmarchyKit::Crypto::kVaultMinChunkSizeBytes
        || spec.chunkSizeBytes > OmarchyKit::Crypto::kVaultMaxChunkSizeBytes)
        return fail(QStringLiteral("invalid_chunk_size"));
    if (spec.totalChunks < 1 || spec.totalChunks > kMaxTotalChunks)
        return fail(QStringLiteral("invalid_total_chunks"));
    if (spec.plaintextTotalBytes <= 0)
        return fail(QStringLiteral("invalid_plaintext_total_bytes"));
    if (spec.totalChunks > std::numeric_limits<qint64>::max() / spec.chunkSizeBytes)
        return fail(QStringLiteral("chunk_size_overflow"));
    const qint64 maxPlaintext = spec.totalChunks * spec.chunkSizeBytes;
    const qint64 minPlaintext = (spec.totalChunks - 1) * spec.chunkSizeBytes + 1;
    if (spec.plaintextTotalBytes < minPlaintext || spec.plaintextTotalBytes > maxPlaintext)
        return fail(QStringLiteral("plaintext_size_chunk_count_mismatch"));
    if (spec.payloadOffsetBytes < 0 || spec.payloadOffsetBytes >= spec.plaintextTotalBytes)
        return fail(QStringLiteral("invalid_payload_offset"));
    const qint64 effectiveLen = spec.payloadLengthBytes > 0
                                    ? spec.payloadLengthBytes
                                    : (spec.plaintextTotalBytes - spec.payloadOffsetBytes);
    if (effectiveLen <= 0 || effectiveLen > spec.plaintextTotalBytes - spec.payloadOffsetBytes)
        return fail(QStringLiteral("invalid_payload_length"));
    const QByteArray mime = spec.mimeType.isEmpty() ? QByteArrayLiteral("application/octet-stream") : spec.mimeType;
    if (!isSafeMimeType(mime))
        return fail(QStringLiteral("invalid_mime_type"));
    return true;
}

QUrl VaultStreamProxy::registerStream(const StreamSpec &rawSpec) {
    if (isPrivacyShieldActive()) {
        purgeAllSensitiveState();
        return QUrl();
    }
    StreamSpec spec = rawSpec;
    // Deep-copy sensitive buffers so this proxy owns refcount-1 allocations that OPENSSL_cleanse
    // wipes directly in place (preventing Qt implicit-sharing CoW detach bypass).
    spec.dek32 = QByteArray(rawSpec.dek32.constData(), rawSpec.dek32.size());
    spec.vaultGrant = QString(rawSpec.vaultGrant.constData(), rawSpec.vaultGrant.size());
    spec.slotId = spec.slotId.trimmed();
    if (spec.mimeType.isEmpty())
        spec.mimeType = QByteArrayLiteral("application/octet-stream");
    if (spec.payloadLengthBytes == 0 && spec.plaintextTotalBytes > spec.payloadOffsetBytes)
        spec.payloadLengthBytes = spec.plaintextTotalBytes - spec.payloadOffsetBytes;
    if (!isValidSpec(spec)) {
        cleanseSpec(spec);
        return QUrl();
    }
    if (!ensureStarted()) {
        cleanseSpec(spec);
        return QUrl();
    }

    if (auto existing = m_slots.find(spec.slotId); existing != m_slots.end()) {
        cleanseSpec(existing->spec);
        evictSlotFromCache(spec.slotId);
    } else {
        while (m_slots.size() >= kMaxRegisteredSlots && !m_slotOrder.isEmpty()) {
            const QString evict = m_slotOrder.dequeue();
            if (auto it = m_slots.find(evict); it != m_slots.end()) {
                cleanseSpec(it->spec);
                m_slots.erase(it);
                evictSlotFromCache(evict);
            }
        }
        m_slotOrder.enqueue(spec.slotId);
    }

    const quint64 rev = ++m_nextRevision;
    const QString slotKey = spec.slotId;
    m_slots.insert(slotKey, SlotEntry{std::move(spec), rev});
    return QUrl(QStringLiteral("http://127.0.0.1:%1/vault/%2/slot/%3/r%4")
                    .arg(m_server.serverPort())
                    .arg(QString::fromLatin1(m_token), slotKey)
                    .arg(rev));
}

void VaultStreamProxy::clearSlot(const QString &slotId) {
    const QString clean = slotId.trimmed();
    if (auto it = m_slots.find(clean); it != m_slots.end()) {
        cleanseSpec(it->spec);
        m_slots.erase(it);
    }
    m_slotOrder.removeAll(clean);
    evictSlotFromCache(clean);
}

bool VaultStreamProxy::hasSlot(const QString &slotId) const {
    return m_slots.contains(slotId.trimmed());
}

VaultStreamProxy::RangeParseResult VaultStreamProxy::parseRangeHeader(const QByteArray &rangeHeader,
                                                                      qint64 totalLength) {
    RangeParseResult res;
    const QByteArray trimmed = rangeHeader.trimmed();
    if (trimmed.isEmpty()) {
        res.status = RangeParseStatus::None;
        return res;
    }
    if (totalLength <= 0) {
        res.status = RangeParseStatus::Unsatisfiable;
        return res;
    }
    if (!trimmed.toLower().startsWith("bytes=")) {
        res.status = RangeParseStatus::Invalid;
        return res;
    }
    const QByteArray spec = trimmed.mid(6).trimmed();
    if (spec.isEmpty() || spec.contains(',')) {
        res.status = RangeParseStatus::Invalid;
        return res;
    }
    const int dash = spec.indexOf('-');
    if (dash < 0 || spec.indexOf('-', dash + 1) >= 0) {
        res.status = RangeParseStatus::Invalid;
        return res;
    }
    const QByteArray startStr = spec.left(dash).trimmed();
    const QByteArray endStr = spec.mid(dash + 1).trimmed();
    if (startStr.isEmpty() && endStr.isEmpty()) {
        res.status = RangeParseStatus::Invalid;
        return res;
    }

    if (startStr.isEmpty()) {
        bool ok = false;
        const qint64 suffix = endStr.toLongLong(&ok);
        if (!ok || suffix < 0) {
            res.status = RangeParseStatus::Invalid;
            return res;
        }
        if (suffix == 0) {
            res.status = RangeParseStatus::Unsatisfiable;
            return res;
        }
        res.status = RangeParseStatus::Valid;
        res.range.start = std::max<qint64>(0, totalLength - suffix);
        res.range.end = totalLength - 1;
        return res;
    }

    bool okStart = false;
    const qint64 start = startStr.toLongLong(&okStart);
    if (!okStart || start < 0) {
        res.status = RangeParseStatus::Invalid;
        return res;
    }
    if (start >= totalLength) {
        res.status = RangeParseStatus::Unsatisfiable;
        return res;
    }
    if (endStr.isEmpty()) {
        res.status = RangeParseStatus::Valid;
        res.range.start = start;
        res.range.end = totalLength - 1;
        return res;
    }

    bool okEnd = false;
    const qint64 end = endStr.toLongLong(&okEnd);
    if (!okEnd || end < start) {
        res.status = RangeParseStatus::Invalid;
        return res;
    }
    res.status = RangeParseStatus::Valid;
    res.range.start = start;
    res.range.end = std::min(end, totalLength - 1);
    return res;
}

std::optional<OmarchyKit::Crypto::VaultMerkleProof> VaultStreamProxy::parseMerkleProofJson(
    const QByteArray &jsonBytes, const QString &expectedBundleId, QString *errorOut) {
    auto fail = [errorOut](const QString &msg) -> std::optional<OmarchyKit::Crypto::VaultMerkleProof> {
        if (errorOut)
            *errorOut = msg;
        return std::nullopt;
    };
    QJsonParseError parseErr;
    const QJsonDocument doc = QJsonDocument::fromJson(jsonBytes, &parseErr);
    if (parseErr.error != QJsonParseError::NoError || !doc.isObject())
        return fail(QStringLiteral("invalid_proof_json"));
    const QJsonObject obj = doc.object();
    if (obj.contains(QStringLiteral("ok")) && !obj.value(QStringLiteral("ok")).toBool(false))
        return fail(QStringLiteral("proof_response_not_ok"));
    if (obj.contains(QStringLiteral("bundle_id"))) {
        if (obj.value(QStringLiteral("bundle_id")).toString() != expectedBundleId)
            return fail(QStringLiteral("proof_bundle_id_mismatch"));
    }

    const QJsonValue idxVal = obj.value(QStringLiteral("chunk_index"));
    const QJsonValue totalVal = obj.value(QStringLiteral("total_chunks"));
    if (!idxVal.isDouble() || !totalVal.isDouble())
        return fail(QStringLiteral("missing_proof_indices"));
    const double idxD = idxVal.toDouble(-1.0);
    const double totalD = totalVal.toDouble(-1.0);
    constexpr double kMaxSafeJsonInt = 9007199254740991.0; // 2^53 - 1
    if (!std::isfinite(idxD) || !std::isfinite(totalD)
        || idxD < 0.0 || idxD > kMaxSafeJsonInt || totalD < 1.0 || totalD > kMaxSafeJsonInt
        || std::floor(idxD) != idxD || std::floor(totalD) != totalD)
        return fail(QStringLiteral("invalid_proof_indices"));

    OmarchyKit::Crypto::VaultMerkleProof proof;
    proof.chunkIndex = static_cast<qint64>(idxD);
    proof.totalChunks = static_cast<qint64>(totalD);
    proof.leafSha256Hex = obj.value(QStringLiteral("leaf_sha256")).toString();
    proof.rootSha256Hex = obj.value(QStringLiteral("root_sha256")).toString();
    if (!isLowerHex64(proof.leafSha256Hex) || !isLowerHex64(proof.rootSha256Hex))
        return fail(QStringLiteral("invalid_proof_hashes"));

    const QJsonValue sibsVal = obj.value(QStringLiteral("siblings"));
    if (!sibsVal.isArray())
        return fail(QStringLiteral("missing_proof_siblings"));
    const QJsonArray sibsArr = sibsVal.toArray();
    if (sibsArr.size() > 64)
        return fail(QStringLiteral("proof_siblings_too_deep"));
    proof.siblings.reserve(sibsArr.size());
    for (const QJsonValue &v : sibsArr) {
        if (!v.isObject())
            return fail(QStringLiteral("invalid_proof_step"));
        const QJsonObject stepObj = v.toObject();
        const QString pos = stepObj.value(QStringLiteral("position")).toString();
        const QString sha = stepObj.value(QStringLiteral("sha256")).toString();
        if ((pos != QLatin1String("left") && pos != QLatin1String("right")) || !isLowerHex64(sha))
            return fail(QStringLiteral("invalid_proof_step_fields"));
        proof.siblings.append(OmarchyKit::Crypto::VaultMerkleProofStep{pos, sha});
    }
    return proof;
}

VaultStreamProxy::DecryptChunkResult VaultStreamProxy::verifyAndDecryptChunk(
    const StreamSpec &spec, qint64 chunkIndex, const QByteArray &ciphertextWithTag,
    const OmarchyKit::Crypto::VaultMerkleProof &proof) {
    DecryptChunkResult res;
    using OmarchyKit::Crypto::VaultBundleCrypto;
    using OmarchyKit::Crypto::kVaultGcmTagBytes;

    const qint64 expectedPlainLen = expectedPlaintextChunkSize(spec, chunkIndex);
    if (expectedPlainLen <= 0) {
        res.error = QStringLiteral("chunk_index_out_of_range");
        return res;
    }
    if (ciphertextWithTag.size() != expectedPlainLen + kVaultGcmTagBytes) {
        res.error = QStringLiteral("ciphertext_length_mismatch");
        return res;
    }

    // 1. Verify proof metadata binds to the exact expected chunk, totalChunks, and pinned Merkle root.
    if (proof.chunkIndex != chunkIndex || proof.totalChunks != spec.totalChunks) {
        res.error = QStringLiteral("merkle_proof_index_mismatch");
        return res;
    }
    if (proof.rootSha256Hex != spec.ciphertextMerkleSha256) {
        res.error = QStringLiteral("merkle_root_mismatch");
        return res;
    }

    // 2. Verify domain-separated leaf hash of fetched ciphertext matches proof leaf.
    const QByteArray leaf32 = VaultBundleCrypto::computeChunkLeafHash32(chunkIndex, ciphertextWithTag);
    const QString leafHex = QString::fromLatin1(leaf32.toHex());
    if (leafHex != proof.leafSha256Hex) {
        res.error = QStringLiteral("merkle_leaf_mismatch");
        return res;
    }

    // 3. Verify full Merkle inclusion path (exact depth & bit-path parity enforced by OmarchyKit).
    if (!VaultBundleCrypto::verifyChunkMerkleProof(proof)) {
        res.error = QStringLiteral("merkle_proof_invalid");
        return res;
    }

    // 4. Derive per-chunk key, nonce, and canonical AAD, then decrypt + authenticate AES-256-GCM.
    QByteArray chunkKey = VaultBundleCrypto::deriveChunkKey32(spec.dek32, spec.bundleId, spec.manifestSha256, chunkIndex);
    QByteArray nonce = VaultBundleCrypto::deriveChunkNonce12(spec.dek32, spec.bundleId, spec.manifestSha256, chunkIndex);
    const QByteArray aad = VaultBundleCrypto::buildChunkAadBytes(
        spec.bundleId, spec.domainId, spec.manifestSha256, chunkIndex, spec.totalChunks,
        chunkIndex == (spec.totalChunks - 1));

    struct KeyGuard {
        QByteArray &k;
        QByteArray &n;
        ~KeyGuard() {
            secureZeroByteArray(k);
            secureZeroByteArray(n);
        }
    } guard{chunkKey, nonce};

    if (chunkKey.size() != 32 || nonce.size() != 12) {
        res.error = QStringLiteral("chunk_key_derivation_failed");
        return res;
    }

    EVP_CIPHER_CTX *ctx = EVP_CIPHER_CTX_new();
    if (!ctx) {
        res.error = QStringLiteral("evp_ctx_alloc_failed");
        return res;
    }
    struct CtxGuard {
        EVP_CIPHER_CTX *c;
        ~CtxGuard() { EVP_CIPHER_CTX_free(c); }
    } ctxGuard{ctx};

    QByteArray plaintext(static_cast<int>(expectedPlainLen), Qt::Uninitialized);
    const auto *ctPtr = reinterpret_cast<const unsigned char *>(ciphertextWithTag.constData());
    const auto *tagPtr = ctPtr + expectedPlainLen;
    int outLen1 = 0;
    int outLen2 = 0;

    bool ok = EVP_DecryptInit_ex(ctx, EVP_aes_256_gcm(), nullptr, nullptr, nullptr) == 1
              && EVP_CIPHER_CTX_ctrl(ctx, EVP_CTRL_GCM_SET_IVLEN, nonce.size(), nullptr) == 1
              && EVP_DecryptInit_ex(ctx, nullptr, nullptr,
                                    reinterpret_cast<const unsigned char *>(chunkKey.constData()),
                                    reinterpret_cast<const unsigned char *>(nonce.constData())) == 1
              && EVP_DecryptUpdate(ctx, nullptr, &outLen1,
                                   reinterpret_cast<const unsigned char *>(aad.constData()),
                                   static_cast<int>(aad.size())) == 1
              && EVP_DecryptUpdate(ctx, reinterpret_cast<unsigned char *>(plaintext.data()), &outLen1,
                                   ctPtr, static_cast<int>(expectedPlainLen)) == 1
              && EVP_CIPHER_CTX_ctrl(ctx, EVP_CTRL_GCM_SET_TAG, kVaultGcmTagBytes,
                                     const_cast<unsigned char *>(tagPtr)) == 1
              && EVP_DecryptFinal_ex(ctx, reinterpret_cast<unsigned char *>(plaintext.data()) + outLen1,
                                     &outLen2) == 1;

    if (!ok || (outLen1 + outLen2) != expectedPlainLen) {
        secureZeroByteArray(plaintext);
        res.error = QStringLiteral("aead_auth_failed");
        return res;
    }

    res.ok = true;
    res.plaintext = std::move(plaintext);
    return res;
}

const QByteArray *VaultStreamProxy::lookupCachedChunk(const CacheKey &key) {
    for (int i = 0; i < m_cache.size(); ++i) {
        if (m_cache.at(i).key == key) {
            if (i != m_cache.size() - 1)
                m_cache.move(i, m_cache.size() - 1);
            return &m_cache.back().plaintext;
        }
    }
    return nullptr;
}

void VaultStreamProxy::insertCachedChunk(const CacheKey &key, QByteArray plaintext) {
    for (int i = 0; i < m_cache.size(); ++i) {
        if (m_cache.at(i).key == key) {
            secureZeroByteArray(m_cache[i].plaintext);
            m_cache.removeAt(i);
            break;
        }
    }
    while (m_cache.size() >= kMaxCachedChunks) {
        secureZeroByteArray(m_cache.first().plaintext);
        m_cache.removeFirst();
    }
    m_cache.append(CacheEntry{key, std::move(plaintext)});
}

void VaultStreamProxy::evictSlotFromCache(const QString &slotId) {
    for (int i = m_cache.size() - 1; i >= 0; --i) {
        if (m_cache.at(i).key.slotId == slotId) {
            secureZeroByteArray(m_cache[i].plaintext);
            m_cache.removeAt(i);
        }
    }
}

void VaultStreamProxy::clearCacheSecure() {
    for (CacheEntry &entry : m_cache) {
        secureZeroByteArray(entry.plaintext);
    }
    m_cache.clear();
}

void VaultStreamProxy::handleNewConnection() {
    while (QTcpSocket *socket = m_server.nextPendingConnection()) {
        if (m_activeSockets.size() >= kMaxConcurrentSockets) {
            sendSimpleResponse(socket, 503, "Service Unavailable", "text/plain", "too many connections\n");
            socket->deleteLater();
            continue;
        }
        m_activeSockets.insert(socket);
        auto buffer = std::make_shared<QByteArray>();
        auto handled = std::make_shared<bool>(false);
        auto *idleTimer = new QTimer(socket);
        idleTimer->setSingleShot(true);
        idleTimer->setInterval(kSocketIdleTimeoutMs);
        connect(idleTimer, &QTimer::timeout, socket, [this, socket, handled] {
            if (!*handled) {
                *handled = true;
                sendSimpleResponse(socket, 408, "Request Timeout", "text/plain", "request timeout\n");
            } else {
                socket->abort();
            }
        });
        idleTimer->start();

        connect(socket, &QTcpSocket::disconnected, this, [this, socket] {
            m_activeSockets.remove(socket);
            socket->deleteLater();
        });
        connect(socket, &QTcpSocket::readyRead, this, [this, socket, buffer, handled, idleTimer] {
            if (*handled)
                return;
            buffer->append(socket->read(kMaxRequestBytes - buffer->size()));
            if (buffer->size() >= kMaxRequestBytes && !buffer->contains("\r\n\r\n")) {
                *handled = true;
                idleTimer->stop();
                sendSimpleResponse(socket, 431, "Request Header Fields Too Large", "text/plain", "headers too large\n");
                return;
            }
            if (buffer->contains("\r\n\r\n")) {
                *handled = true;
                idleTimer->stop();
                handleHttpRequest(socket, *buffer);
            }
        });
    }
}

void VaultStreamProxy::handleHttpRequest(QTcpSocket *socket, const QByteArray &rawRequest) {
    const int hdrEnd = rawRequest.indexOf("\r\n\r\n");
    const QList<QByteArray> headerLines = rawRequest.left(hdrEnd).split('\n');
    if (headerLines.isEmpty()) {
        sendSimpleResponse(socket, 400, "Bad Request", "text/plain", "malformed request\n");
        return;
    }

    const QByteArray requestLine = headerLines.first().trimmed();
    const QList<QByteArray> reqParts = requestLine.split(' ');
    if (reqParts.size() != 3 || (reqParts.at(2) != "HTTP/1.1" && reqParts.at(2) != "HTTP/1.0")) {
        sendSimpleResponse(socket, 400, "Bad Request", "text/plain", "malformed request line\n");
        return;
    }

    const QByteArray method = reqParts.at(0);
    if (method != "GET" && method != "HEAD") {
        sendSimpleResponse(socket, 405, "Method Not Allowed", "text/plain", "method not allowed\n");
        return;
    }
    const bool headOnly = (method == "HEAD");

    QString hostHeader;
    QByteArray rangeHeader;
    int hostCount = 0;
    int rangeCount = 0;
    bool hasOriginHeader = false;
    bool hasBadFraming = false;
    for (int i = 1; i < headerLines.size(); ++i) {
        const QByteArray ln = headerLines.at(i).trimmed();
        if (ln.isEmpty())
            continue;
        const int colon = ln.indexOf(':');
        if (colon <= 0) {
            hasBadFraming = true;
            break;
        }
        const QByteArray name = ln.left(colon).trimmed().toLower();
        const QByteArray val = ln.mid(colon + 1).trimmed();
        if (name == "host") {
            ++hostCount;
            hostHeader = QString::fromLatin1(val);
        } else if (name == "origin") {
            hasOriginHeader = true;
        } else if (name == "range") {
            ++rangeCount;
            rangeHeader = val;
        } else if (name == "transfer-encoding") {
            hasBadFraming = true;
        } else if (name == "content-length") {
            bool ok = false;
            const qint64 cl = val.toLongLong(&ok);
            if (!ok || cl != 0)
                hasBadFraming = true;
        }
    }

    if (hasBadFraming || hostCount != 1 || rangeCount > 1) {
        sendSimpleResponse(socket, 400, "Bad Request", "text/plain", "invalid headers\n", headOnly);
        return;
    }
    if (hasOriginHeader || !isStrictLoopbackHostHeader(hostHeader, m_server.serverPort())) {
        sendSimpleResponse(socket, 403, "Forbidden", "text/plain", "forbidden\n", headOnly);
        return;
    }
    if (isPrivacyShieldActive()) {
        purgeSensitiveStateInternal(socket);
        sendSimpleResponse(socket, 403, "Forbidden", "text/plain", "privacy shield active\n", headOnly,
                           "X-Omarchy-Privacy-Shield: local_only\r\n");
        return;
    }

    const QString rawTarget = QString::fromUtf8(reqParts.at(1));
    if (rawTarget.contains(QLatin1Char('?'))) {
        sendSimpleResponse(socket, 400, "Bad Request", "text/plain", "query strings forbidden\n", headOnly);
        return;
    }
    // Expected: /vault/<token>/slot/<slotId>/r<rev>
    const QStringList segs = rawTarget.split(QLatin1Char('/'), Qt::SkipEmptyParts);
    if (segs.size() != 5 || segs.at(0) != QLatin1String("vault") || segs.at(2) != QLatin1String("slot")
        || !segs.at(4).startsWith(QLatin1Char('r'))) {
        sendSimpleResponse(socket, 404, "Not Found", "text/plain", "not found\n", headOnly);
        return;
    }
    if (!omarchy::fs::constantTimeEquals(segs.at(1).toLatin1(), m_token)) {
        sendSimpleResponse(socket, 403, "Forbidden", "text/plain", "forbidden\n", headOnly);
        return;
    }

    bool revOk = false;
    const quint64 requestedRev = segs.at(4).mid(1).toULongLong(&revOk);
    const QString slotId = segs.at(3);
    const auto slotIt = m_slots.constFind(slotId);
    if (!revOk || slotIt == m_slots.constEnd() || slotIt->revision != requestedRev) {
        sendSimpleResponse(socket, 404, "Not Found", "text/plain", "unknown stream\n", headOnly);
        return;
    }

    const StreamSpec &spec = slotIt->spec;
    const qint64 totalLen = spec.payloadLengthBytes;
    const RangeParseResult parsedRange = parseRangeHeader(rangeHeader, totalLen);
    if (parsedRange.status == RangeParseStatus::Invalid) {
        sendSimpleResponse(socket, 400, "Bad Request", "text/plain", "invalid range\n", headOnly);
        return;
    }
    if (parsedRange.status == RangeParseStatus::Unsatisfiable) {
        const QByteArray cr = QByteArrayLiteral("Content-Range: bytes */") + QByteArray::number(totalLen) + "\r\n";
        sendSimpleResponse(socket, 416, "Range Not Satisfiable", "text/plain", "range not satisfiable\n", headOnly, cr);
        return;
    }

    const bool isPartial = (parsedRange.status == RangeParseStatus::Valid);
    const qint64 rangeStart = isPartial ? parsedRange.range.start : 0;
    const qint64 rangeEnd = isPartial ? parsedRange.range.end : (totalLen - 1);

    if (headOnly) {
        sendStreamHeaders(socket, spec, isPartial, rangeStart, rangeEnd, totalLen);
        socket->disconnectFromHost();
        return;
    }

    auto tx = std::make_shared<StreamTransfer>();
    tx->socket = socket;
    tx->slotId = slotId;
    tx->slotRevision = slotIt->revision;
    tx->proxyGeneration = m_generation;
    tx->rangeStart = rangeStart;
    tx->rangeEnd = rangeEnd;
    tx->totalPayloadLen = totalLen;
    tx->isPartial = isPartial;
    tx->currentAbsOffset = spec.payloadOffsetBytes + rangeStart;
    tx->endAbsInclusive = spec.payloadOffsetBytes + rangeEnd;

    connect(socket, &QTcpSocket::disconnected, this, [this, tx] {
        tx->failed = true;
        stopStallTimer(tx);
        secureZeroByteArray(tx->chunkBytes);
        tx->proofBytes.clear();
        if (tx->chunkReply) {
            m_activeReplies.remove(tx->chunkReply);
            tx->chunkReply->abort();
            tx->chunkReply->deleteLater();
        }
        if (tx->proofReply) {
            m_activeReplies.remove(tx->proofReply);
            tx->proofReply->abort();
            tx->proofReply->deleteLater();
        }
    });
    connect(socket, &QTcpSocket::bytesWritten, this, [this, tx](qint64) {
        resetStallTimer(tx);
        if (tx->waitingBackpressure && !tx->failed && !tx->finished && tx->socket) {
            const auto sIt = m_slots.constFind(tx->slotId);
            const qint64 lowWater = (sIt != m_slots.constEnd()) ? sIt->spec.chunkSizeBytes : (512 * 1024);
            if (tx->socket->bytesToWrite() <= lowWater) {
                tx->waitingBackpressure = false;
                QTimer::singleShot(0, this, [this, tx] { pumpTransfer(tx); });
            }
        }
    });

    startStallTimer(tx);
    pumpTransfer(tx);
}

void VaultStreamProxy::sendSimpleResponse(QTcpSocket *socket, int statusCode, const QByteArray &reason,
                                          const QByteArray &contentType, const QByteArray &body,
                                          bool headOnly, const QByteArray &extraHeaders) {
    if (!socket || socket->state() == QAbstractSocket::UnconnectedState)
        return;
    QByteArray resp;
    resp.append("HTTP/1.1 ").append(QByteArray::number(statusCode)).append(' ').append(reason).append("\r\n");
    resp.append("Content-Type: ").append(contentType).append("\r\n");
    resp.append("Content-Length: ").append(QByteArray::number(body.size())).append("\r\n");
    resp.append("Cache-Control: no-store\r\n");
    resp.append("X-Content-Type-Options: nosniff\r\n");
    if (!extraHeaders.isEmpty())
        resp.append(extraHeaders);
    resp.append("Connection: close\r\n\r\n");
    if (!headOnly)
        resp.append(body);
    socket->write(resp);
    socket->disconnectFromHost();
}

void VaultStreamProxy::sendStreamHeaders(QTcpSocket *socket, const StreamSpec &spec, bool isPartial,
                                         qint64 rangeStart, qint64 rangeEnd, qint64 totalLength) {
    const qint64 contentLen = (rangeEnd - rangeStart) + 1;
    QByteArray hdr;
    if (isPartial)
        hdr.append("HTTP/1.1 206 Partial Content\r\n");
    else
        hdr.append("HTTP/1.1 200 OK\r\n");
    hdr.append("Content-Type: ").append(spec.mimeType).append("\r\n");
    hdr.append("Accept-Ranges: bytes\r\n");
    hdr.append("Content-Length: ").append(QByteArray::number(contentLen)).append("\r\n");
    if (isPartial) {
        hdr.append("Content-Range: bytes ")
            .append(QByteArray::number(rangeStart))
            .append('-')
            .append(QByteArray::number(rangeEnd))
            .append('/')
            .append(QByteArray::number(totalLength))
            .append("\r\n");
    }
    hdr.append("Cache-Control: no-store\r\n");
    hdr.append("X-Content-Type-Options: nosniff\r\n");
    hdr.append("Connection: close\r\n\r\n");
    socket->write(hdr);
}

void VaultStreamProxy::startStallTimer(const std::shared_ptr<StreamTransfer> &tx) {
    if (!tx || tx->failed || tx->finished)
        return;
    QTimer *timer = new QTimer(this);
    timer->setSingleShot(true);
    tx->stallTimer = timer;
    const std::weak_ptr<StreamTransfer> weakTx(tx);
    connect(timer, &QTimer::timeout, this, [this, weakTx] {
        const auto live = weakTx.lock();
        if (!live || live->failed || live->finished)
            return;
        emit chunkVerificationFailed(live->slotId, live->inFlightChunkIndex, QStringLiteral("transfer_stalled"));
        failTransfer(live, 504, "Gateway Timeout", "transfer stalled\n");
    });
    timer->start(m_transferStallTimeoutMs);
}

void VaultStreamProxy::resetStallTimer(const std::shared_ptr<StreamTransfer> &tx) {
    if (!tx || tx->failed || tx->finished || !tx->stallTimer)
        return;
    tx->stallTimer->start(m_transferStallTimeoutMs);
}

void VaultStreamProxy::stopStallTimer(const std::shared_ptr<StreamTransfer> &tx) {
    if (!tx || !tx->stallTimer)
        return;
    QTimer *timer = tx->stallTimer.data();
    tx->stallTimer.clear();
    timer->stop();
    timer->deleteLater();
}

void VaultStreamProxy::failTransfer(const std::shared_ptr<StreamTransfer> &tx, int statusCode,
                                    const QByteArray &reason, const QByteArray &body) {
    if (tx->failed || tx->finished)
        return;
    tx->failed = true;
    stopStallTimer(tx);
    if (tx->chunkReply) {
        m_activeReplies.remove(tx->chunkReply);
        tx->chunkReply->disconnect(this);
        tx->chunkReply->abort();
        tx->chunkReply->deleteLater();
        tx->chunkReply.clear();
    }
    if (tx->proofReply) {
        m_activeReplies.remove(tx->proofReply);
        tx->proofReply->disconnect(this);
        tx->proofReply->abort();
        tx->proofReply->deleteLater();
        tx->proofReply.clear();
    }
    secureZeroByteArray(tx->chunkBytes);
    tx->proofBytes.clear();
    if (!tx->socket)
        return;
    if (!tx->headersSent) {
        sendSimpleResponse(tx->socket, statusCode, reason, "text/plain", body);
    } else {
        tx->socket->abort();
    }
}

void VaultStreamProxy::pumpTransfer(const std::shared_ptr<StreamTransfer> &tx) {
    if (tx->failed || tx->finished || !tx->socket || tx->socket->state() != QAbstractSocket::ConnectedState)
        return;
    if (tx->proxyGeneration != m_generation) {
        failTransfer(tx, 503, "Service Unavailable", "proxy reset\n");
        return;
    }
    if (isPrivacyShieldActive()) {
        purgeSensitiveStateInternal(tx->headersSent ? nullptr : tx->socket.data());
        failTransfer(tx, 403, "Forbidden", "privacy shield active\n");
        return;
    }

    const auto slotIt = m_slots.constFind(tx->slotId);
    if (slotIt == m_slots.constEnd() || slotIt->revision != tx->slotRevision) {
        failTransfer(tx, 404, "Not Found", "stream closed\n");
        return;
    }
    const StreamSpec &spec = slotIt->spec;

    const qint64 highWaterBytes = std::min<qint64>(spec.chunkSizeBytes * 2, 4 * 1024 * 1024);
    while (tx->currentAbsOffset <= tx->endAbsInclusive) {
        if (tx->socket->bytesToWrite() >= highWaterBytes) {
            tx->waitingBackpressure = true;
            return;
        }
        const qint64 chunkIdx = tx->currentAbsOffset / spec.chunkSizeBytes;
        const CacheKey key{tx->slotId, tx->slotRevision, chunkIdx};
        const QByteArray *cached = lookupCachedChunk(key);
        if (!cached) {
            fetchChunkAndProof(tx, chunkIdx);
            return;
        }
        const qint64 offsetInChunk = tx->currentAbsOffset % spec.chunkSizeBytes;
        const qint64 availInChunk = cached->size() - offsetInChunk;
        const qint64 remainingWanted = (tx->endAbsInclusive - tx->currentAbsOffset) + 1;
        const qint64 toWrite = std::min(availInChunk, remainingWanted);
        if (toWrite <= 0) {
            failTransfer(tx, 502, "Bad Gateway", "chunk boundary error\n");
            return;
        }
        if (!tx->headersSent) {
            sendStreamHeaders(tx->socket, spec, tx->isPartial, tx->rangeStart, tx->rangeEnd, tx->totalPayloadLen);
            tx->headersSent = true;
        }
        tx->socket->write(cached->constData() + offsetInChunk, toWrite);
        tx->currentAbsOffset += toWrite;
        resetStallTimer(tx);
    }

    tx->finished = true;
    stopStallTimer(tx);
    tx->socket->disconnectFromHost();
}

void VaultStreamProxy::fetchChunkAndProof(const std::shared_ptr<StreamTransfer> &tx, qint64 chunkIndex) {
    const auto slotIt = m_slots.constFind(tx->slotId);
    if (slotIt == m_slots.constEnd() || slotIt->revision != tx->slotRevision) {
        failTransfer(tx, 404, "Not Found", "stream closed\n");
        return;
    }
    const StreamSpec &spec = slotIt->spec;
    const qint64 expectedPlainLen = expectedPlaintextChunkSize(spec, chunkIndex);
    if (expectedPlainLen <= 0) {
        failTransfer(tx, 502, "Bad Gateway", "invalid chunk index\n");
        return;
    }
    const qint64 maxCipherBytes = expectedPlainLen + OmarchyKit::Crypto::kVaultGcmTagBytes;

    const QUrl chunkUrl = buildChildUrl(spec.bundleBaseUrl, QStringLiteral("/chunks/%1").arg(chunkIndex));
    QUrlQuery proofQuery;
    proofQuery.addQueryItem(QStringLiteral("chunk"), QString::number(chunkIndex));
    const QUrl proofUrl = buildChildUrl(spec.bundleBaseUrl, QStringLiteral("/merkle-proof"), proofQuery);

    QString dnsErr;
    if (!isAllowedResolvedUpstreamUrl(chunkUrl, spec.allowLoopback, &dnsErr)
        || !isAllowedResolvedUpstreamUrl(proofUrl, spec.allowLoopback, &dnsErr)) {
        failTransfer(tx, 502, "Bad Gateway", "upstream host rejected\n");
        return;
    }

    auto makeReq = [&spec](const QUrl &url) {
        QNetworkRequest req(url);
        req.setAttribute(QNetworkRequest::RedirectPolicyAttribute, QNetworkRequest::ManualRedirectPolicy);
        req.setTransferTimeout(kUpstreamTimeoutMs);
        req.setRawHeader("User-Agent", kProxyUserAgent);
        req.setRawHeader("Authorization", QByteArrayLiteral("VaultGrant ") + spec.vaultGrant.toUtf8());
        req.setRawHeader("Cache-Control", "no-store");
        return req;
    };

    tx->inFlightChunkIndex = chunkIndex;
    tx->chunkBytes.clear();
    tx->proofBytes.clear();
    tx->chunkDone = false;
    tx->proofDone = false;
    tx->chunkOk = false;
    tx->proofOk = false;

    QNetworkReply *chunkReply = m_network.get(makeReq(chunkUrl));
    QNetworkReply *proofReply = m_network.get(makeReq(proofUrl));
    chunkReply->setReadBufferSize(maxCipherBytes + 1024);
    proofReply->setReadBufferSize(kMaxProofJsonBytes + 1024);
    tx->chunkReply = chunkReply;
    tx->proofReply = proofReply;
    m_activeReplies.insert(chunkReply);
    m_activeReplies.insert(proofReply);

    connect(chunkReply, &QNetworkReply::readyRead, this, [this, tx, chunkReply, maxCipherBytes] {
        if (tx->failed || tx->proxyGeneration != m_generation)
            return;
        resetStallTimer(tx);
        const qint64 allowance = (maxCipherBytes - tx->chunkBytes.size()) + 1;
        if (allowance <= 0) {
            chunkReply->abort();
            return;
        }
        const QByteArray piece = chunkReply->read(allowance);
        if (tx->chunkBytes.size() + piece.size() > maxCipherBytes) {
            chunkReply->abort();
            return;
        }
        tx->chunkBytes.append(piece);
    });
    connect(proofReply, &QNetworkReply::readyRead, this, [this, tx, proofReply] {
        if (tx->failed || tx->proxyGeneration != m_generation)
            return;
        resetStallTimer(tx);
        const qint64 allowance = (kMaxProofJsonBytes - tx->proofBytes.size()) + 1;
        if (allowance <= 0) {
            proofReply->abort();
            return;
        }
        const QByteArray piece = proofReply->read(allowance);
        if (tx->proofBytes.size() + piece.size() > kMaxProofJsonBytes) {
            proofReply->abort();
            return;
        }
        tx->proofBytes.append(piece);
    });

    connect(chunkReply, &QNetworkReply::finished, this, [this, tx, chunkReply, chunkIndex] {
        m_activeReplies.remove(chunkReply);
        const int httpStatus = chunkReply->attribute(QNetworkRequest::HttpStatusCodeAttribute).toInt();
        const bool hasRedirect = chunkReply->attribute(QNetworkRequest::RedirectionTargetAttribute).isValid();
        tx->chunkOk = (chunkReply->error() == QNetworkReply::NoError && !hasRedirect && httpStatus == 200);
        tx->chunkDone = true;
        chunkReply->deleteLater();
        onChunkOrProofFinished(tx, chunkIndex);
    });
    connect(proofReply, &QNetworkReply::finished, this, [this, tx, proofReply, chunkIndex] {
        m_activeReplies.remove(proofReply);
        const int httpStatus = proofReply->attribute(QNetworkRequest::HttpStatusCodeAttribute).toInt();
        const bool hasRedirect = proofReply->attribute(QNetworkRequest::RedirectionTargetAttribute).isValid();
        tx->proofOk = (proofReply->error() == QNetworkReply::NoError && !hasRedirect && httpStatus == 200);
        tx->proofDone = true;
        proofReply->deleteLater();
        onChunkOrProofFinished(tx, chunkIndex);
    });
}

void VaultStreamProxy::onChunkOrProofFinished(const std::shared_ptr<StreamTransfer> &tx, qint64 chunkIndex) {
    if (tx->failed || tx->finished || tx->inFlightChunkIndex != chunkIndex)
        return;
    resetStallTimer(tx);
    if (!tx->chunkDone || !tx->proofDone)
        return;

    if (tx->proxyGeneration != m_generation || !tx->socket) {
        failTransfer(tx, 503, "Service Unavailable", "proxy reset\n");
        return;
    }
    if (isPrivacyShieldActive()) {
        purgeSensitiveStateInternal(tx->headersSent ? nullptr : tx->socket.data());
        failTransfer(tx, 403, "Forbidden", "privacy shield active\n");
        return;
    }
    if (!tx->chunkOk || !tx->proofOk) {
        emit chunkVerificationFailed(tx->slotId, chunkIndex, QStringLiteral("upstream_fetch_failed"));
        failTransfer(tx, 502, "Bad Gateway", "upstream fetch failed\n");
        return;
    }

    const auto slotIt = m_slots.constFind(tx->slotId);
    if (slotIt == m_slots.constEnd() || slotIt->revision != tx->slotRevision) {
        failTransfer(tx, 404, "Not Found", "stream closed\n");
        return;
    }
    const StreamSpec &spec = slotIt->spec;

    QString parseErr;
    const auto proof = parseMerkleProofJson(tx->proofBytes, spec.bundleId, &parseErr);
    tx->proofBytes.clear();
    if (!proof.has_value()) {
        secureZeroByteArray(tx->chunkBytes);
        emit chunkVerificationFailed(tx->slotId, chunkIndex, parseErr);
        failTransfer(tx, 502, "Bad Gateway", "invalid merkle proof\n");
        return;
    }

    DecryptChunkResult dec = verifyAndDecryptChunk(spec, chunkIndex, tx->chunkBytes, *proof);
    secureZeroByteArray(tx->chunkBytes);
    if (!dec.ok) {
        emit chunkVerificationFailed(tx->slotId, chunkIndex, dec.error);
        failTransfer(tx, 502, "Bad Gateway", "chunk verification failed\n");
        return;
    }

    insertCachedChunk(CacheKey{tx->slotId, tx->slotRevision, chunkIndex}, std::move(dec.plaintext));
    QTimer::singleShot(0, this, [this, tx] { pumpTransfer(tx); });
}
