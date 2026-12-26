// SPDX-License-Identifier: MIT
#include "playlist_review.h"
#include "platform/app_identity.h"

#include <omarchy_kit/agent_mesh/privacy_shield_lock.hpp>
#include <omarchy_kit/crypto/jcs_canonicalizer.hpp>
#include <omarchy_kit/crypto/playlist_handoff_wire.hpp>

#include <QCryptographicHash>
#include <QDateTime>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QJsonArray>
#include <QProcess>
#include <QRegularExpression>
#include <QUuid>
#include <QUrl>

#include <cmath>
#include <fcntl.h>
#include <linux/openat2.h>
#include <sys/syscall.h>
#include <unistd.h>

namespace omarchy::bezz {
namespace {

using OmarchyKit::Crypto::JcsCanonicalizer;

constexpr qint64 maxDurationMs = 8640000000LL;

QString hexDigest(const QByteArray &bytes) {
    return QString::fromLatin1(QCryptographicHash::hash(bytes, QCryptographicHash::Sha256).toHex());
}

bool validDigest(const QString &value) {
    static const QRegularExpression hex(QStringLiteral("\\A[0-9a-f]{64}\\z"));
    return hex.match(value).hasMatch();
}

struct Descriptor {
    int fd;
    explicit Descriptor(int value) : fd(value) {}
    Descriptor(const Descriptor &) = delete;
    Descriptor &operator=(const Descriptor &) = delete;
    ~Descriptor() {
        if (fd >= 0)
            ::close(fd);
    }
};

bool cleanPath(const QString &path, bool absolute) {
    return !path.isEmpty() && path != "/" && path != "." && path != ".." && !path.startsWith("../")
        && path.startsWith('/') == absolute && QDir::cleanPath(path) == path
        && !path.contains(QChar::Null) && QFile::decodeName(QFile::encodeName(path)) == path;
}

int openDirectory(const QString &path) {
    if (!cleanPath(path, true))
        return -1;
    struct open_how how {};
    how.flags = O_RDONLY | O_DIRECTORY | O_CLOEXEC;
    how.resolve = RESOLVE_NO_SYMLINKS;
    return static_cast<int>(::syscall(SYS_openat2, AT_FDCWD, QFile::encodeName(path).constData(),
                                      &how, sizeof(how)));
}

int openSource(const LocalInput &input, struct stat &snapshot) {
    if (!cleanPath(input.relative, false))
        return -1;
    const Descriptor root(openDirectory(input.root));
    if (root.fd < 0)
        return -1;

    // Resolve once under the chosen directory. Check the inode before opening for
    // data so selecting a device or FIFO cannot start an unintended operation.
    struct open_how how {};
    how.flags = O_PATH | O_CLOEXEC;
    how.resolve = RESOLVE_BENEATH | RESOLVE_NO_SYMLINKS | RESOLVE_NO_XDEV;
    const Descriptor entry(static_cast<int>(::syscall(
        SYS_openat2, root.fd, QFile::encodeName(input.relative).constData(), &how, sizeof(how))));
    struct stat info {};
    if (entry.fd < 0 || ::fstat(entry.fd, &info) != 0 || !S_ISREG(info.st_mode)
        || info.st_size <= 0 || info.st_size > JcsCanonicalizer::kMaxSafeInteger)
        return -1;
    snapshot = info;
    const auto pinned = QByteArray("/proc/self/fd/") + QByteArray::number(entry.fd);
    return ::open(pinned.constData(), O_RDONLY | O_CLOEXEC | O_NOCTTY);
}

bool sameRevision(const struct stat &a, const struct stat &b) {
    return a.st_dev == b.st_dev && a.st_ino == b.st_ino && a.st_size == b.st_size
        && a.st_mtim.tv_sec == b.st_mtim.tv_sec && a.st_mtim.tv_nsec == b.st_mtim.tv_nsec
        && a.st_ctim.tv_sec == b.st_ctim.tv_sec && a.st_ctim.tv_nsec == b.st_ctim.tv_nsec;
}

QStringList inputIdentity(const LocalInput &input) {
    return {input.root, input.relative, input.playlistPath, input.itemId,
            input.expectedSha256.value_or(QString()), input.expectedRevision.value_or(QString())};
}

// Read the exact PlaylistCodec::toBundleJson export. The general import path
// clears the channel ID, fixes URLs and drops invalid rows, so it cannot be
// used to establish membership or identify the original private revision.
std::optional<QString> readPlaylistRevision(const LocalInput &input) {
    if (input.playlistPath.isEmpty() && input.itemId.isEmpty() && !input.expectedRevision)
        return QString();
    if (!cleanPath(input.playlistPath, true) || !cleanPath(input.root, true)
        || !cleanPath(input.relative, false) || input.itemId.trimmed().isEmpty()
        || (input.expectedRevision && !validDigest(*input.expectedRevision)))
        return std::nullopt;

    constexpr int maxBytes = 2 * 1024 * 1024;
    constexpr int maxItems = 250;
    LocalInput bundle;
    bundle.root = QFileInfo(input.playlistPath).path();
    bundle.relative = QFileInfo(input.playlistPath).fileName();
    struct stat before {}, after {};
    const Descriptor fd(openSource(bundle, before));
    QFile file;
    if (fd.fd < 0 || before.st_size > maxBytes || !file.open(fd.fd, QIODevice::ReadOnly))
        return std::nullopt;
    const auto bytes = file.read(maxBytes + 1);
    if (file.error() != QFileDevice::NoError || bytes.size() != before.st_size)
        return std::nullopt;
    const auto revision = hexDigest(bytes);
    if (input.expectedRevision && revision != *input.expectedRevision)
        return std::nullopt;

    const auto doc = JcsCanonicalizer::parseStrictJson(bytes);
    if (!doc || !doc->isObject())
        return std::nullopt;
    const auto channel = doc->object();
    const auto items = channel.value("items").toArray();
    if (channel.value("format") != "aimvc-playlist" || channel.value("version").toInt(-1) != 1
        || channel.value("id").toString().trimmed().isEmpty() || items.isEmpty() || items.size() > maxItems)
        return std::nullopt;

    // Compare with the already chosen path. Never follow URLs supplied by a
    // playlist, even a second playable URL on the selected row.
    const auto source = QUrl::fromLocalFile(input.root + "/" + input.relative);
    const auto matches = [&](const QJsonValue &value) {
        return value.isString() && (value.toString() == source.toString()
            || value.toString() == source.toString(QUrl::FullyEncoded));
    };
    bool found = false;
    for (const auto &entry : items) {
        if (!entry.isObject())
            return std::nullopt;
        const auto item = entry.toObject();
        if (item.value("id").toString() != input.itemId)
            continue;
        if (found || item.value("connector") != "local" || item.value("live") != QJsonValue(false)
            || !matches(item.value("sourceUri")) || !matches(item.value("playableUrl")))
            return std::nullopt;
        found = true;
    }
    const Descriptor current(openSource(bundle, after));
    if (!found || current.fd < 0 || !sameRevision(before, after))
        return std::nullopt;
    return revision;
}

bool probe(int fd, const QString &demuxer, Source &source) {
    // Never hand the filename to a subprocess. The seekable descriptor is its
    // only permitted input. Do not inherit FFREPORT or other caller settings.
    QProcess reader;
    QProcessEnvironment env;
    env.insert("LC_ALL", "C");
    reader.setProcessEnvironment(env);
    reader.setStandardErrorFile(QProcess::nullDevice());
    reader.setUnixProcessParameters(QProcess::UnixProcessFlag::CloseFileDescriptors);
    reader.setChildProcessModifier([fd, &reader] {
        if (::dup2(fd, STDIN_FILENO) < 0)
            reader.failChildProcessModifier("Cannot attach input");
    });
    reader.start("/usr/bin/ffprobe",
                 {"-v", "error", "-protocol_whitelist", "fd", "-f", demuxer, "-max_streams", "32",
                  "-show_entries", "stream=codec_type:stream_disposition=attached_pic:format=duration",
                  "-of", "json", "-fd", "0", "-i", "fd:"});
    if (!reader.waitForFinished(30000)) {
        reader.kill();
        reader.waitForFinished(1000);
        return false;
    }
    if (reader.exitStatus() != QProcess::NormalExit || reader.exitCode() != 0)
        return false;

    const auto report = QJsonDocument::fromJson(reader.readAllStandardOutput()).object();
    const auto streams = report.value("streams").toArray();
    for (const auto &stream : streams) {
        const auto info = stream.toObject();
        if (info.value("codec_type") == "video"
            && info.value("disposition").toObject().value("attached_pic").toInt(-1) == 0) {
            source.mediaType = "video";
            break;
        }
        if (info.value("codec_type") == "audio")
            source.mediaType = "audio";
    }

    // ffprobe reports seconds with six decimals. Truncate partial milliseconds
    // so the exclusive out point never rounds past the end of the recording.
    static const QRegularExpression seconds(QStringLiteral("\\A([0-9]{1,7})\\.([0-9]{3})[0-9]{3}\\z"));
    const auto duration = seconds.match(report.value("format").toObject().value("duration").toString());
    if (!duration.hasMatch() || source.mediaType.isEmpty())
        return false;
    source.durationMs = duration.captured(1).toLongLong() * 1000 + duration.captured(2).toInt();
    return source.durationMs > 0 && source.durationMs <= maxDurationMs;
}

} // namespace

bool reviewBlocked() {
    using OmarchyKit::AgentMesh::PrivacyShieldLock;
    const auto blocked = [](const QString &dir) {
        const auto state = PrivacyShieldLock::inspectLockDir(dir, false);
        return state.shieldActive || state.dirInvalidOrUnreadable || !state.errors.isEmpty();
    };
    const auto extra = AppIdentity{}.readEnv("PRIVACY_LOCK_DIR");
    return blocked(PrivacyShieldLock::defaultLockDir()) || (!extra.isEmpty() && blocked(extra));
}

bool Selection::valid() const {
    return (target == "squircle" || target == "open-creator-studio")
        && (screening == "unreviewed" || screening == "needs_fix")
        && inMs >= 0 && inMs < outMs && outMs <= maxDurationMs;
}

std::optional<Source> LocalInput::inspect(QString &error) {
    m_snapshot = {};
    m_inspectedInput.clear();
    m_playlistRevision.clear();
    if (reviewBlocked()) {
        error = "Privacy Shield prevents local review.";
        return std::nullopt;
    }
    if (expectedSha256 && !validDigest(*expectedSha256)) {
        error = "Use the complete lowercase SHA-256 from the approved inventory.";
        return std::nullopt;
    }
    const auto suffix = QFileInfo(relative).suffix().toLower();
    if (suffix != "mp4" && suffix != "mov" && suffix != "m4a" && suffix != "wav") {
        error = "Choose one MP4, MOV, M4A or WAV recording.";
        return std::nullopt;
    }

    const auto revision = readPlaylistRevision(*this);
    if (!revision) {
        error = "Check the Rocks export, current revision and selected local item.";
        return std::nullopt;
    }
    struct stat before {};
    const Descriptor file(openSource(*this, before));
    if (file.fd < 0) {
        error = "Choose a regular file inside the approved folder without links or mount crossings.";
        return std::nullopt;
    }
    Source source;
    source.bytes = before.st_size;
    if (!probe(file.fd, suffix == "wav" ? "wav" : "mov", source)) {
        error = "Cannot inspect this recording. Check the format and ffprobe fd support.";
        return std::nullopt;
    }

    QByteArray buffer(1024 * 1024, Qt::Uninitialized);
    QCryptographicHash digest(QCryptographicHash::Sha256);
    for (qint64 offset = 0; offset < source.bytes;) {
        if (reviewBlocked()) {
            error = "Privacy Shield interrupted local review.";
            return std::nullopt;
        }
        const auto n = ::pread(file.fd, buffer.data(), qMin(buffer.size(), source.bytes - offset), offset);
        if (n <= 0) {
            error = "Cannot read the full recording. Check the source and try again.";
            return std::nullopt;
        }
        digest.addData(QByteArrayView(buffer.constData(), n));
        offset += n;
    }
    source.sha256 = QString::fromLatin1(digest.result().toHex());
    if (expectedSha256 && *expectedSha256 != source.sha256) {
        error = "The recording differs from the expected SHA-256. Recheck the source.";
        return std::nullopt;
    }
    m_snapshot = before;
    m_inspectedInput = inputIdentity(*this);
    m_playlistRevision = *revision;
    if (!unchanged()) {
        m_inspectedInput.clear();
        m_playlistRevision.clear();
        error = "Source or playlist changed during inspection. Review the selection again.";
        return std::nullopt;
    }
    error.clear();
    return source;
}

bool LocalInput::unchanged() const {
    if (reviewBlocked() || inputIdentity(*this) != m_inspectedInput)
        return false;
    const auto revision = readPlaylistRevision(*this);
    if (!revision || *revision != m_playlistRevision)
        return false;
    struct stat current {};
    const Descriptor file(openSource(*this, current));
    return file.fd >= 0 && sameRevision(m_snapshot, current) && !reviewBlocked();
}

std::optional<Proposal> freeze(const Source &source, const Selection &selection, QString &error) {
    using namespace OmarchyKit::Crypto;
    if (reviewBlocked()) {
        error = "Privacy Shield prevents local review.";
        return std::nullopt;
    }
    if (!validDigest(source.sha256) || source.bytes <= 0 || source.bytes > JcsCanonicalizer::kMaxSafeInteger
        || source.durationMs <= 0 || source.durationMs > maxDurationMs
        || (source.mediaType != "audio" && source.mediaType != "video")) {
        error = "Supply a lowercase SHA-256, positive size and duration, and audio or video type.";
        return std::nullopt;
    }
    if (!selection.valid() || selection.outMs > source.durationMs) {
        error = "Check the target and screening status. End the range within the recording after its start.";
        return std::nullopt;
    }

    PlaylistHandoffItemV1 item;
    item.assetSha256 = source.sha256;
    item.sizeBytes = source.bytes;
    item.durationSec = static_cast<double>(source.durationMs) / 1000;
    item.mediaType = source.mediaType;
    item.title = "Selection 1";
    item.inMs = selection.inMs;
    item.outMs = selection.outMs;
    item.screeningVerdict = selection.screening;

    error = "Cannot encode the selection. Check OmarchyKit playlist v1 support.";
    const auto revision = JcsCanonicalizer::canonicalize(item.toJson());
    if (!revision)
        return std::nullopt;

    // The revision is stable across reviewers. A fresh proposal is a distinct
    // request. Reuse saved bytes (including both IDs) for any later retry.
    const auto nonce = QUuid::createUuid().toString(QUuid::Id128);
    PlaylistHandoffV1 message;
    message.handoffId = "pho_" + nonce;
    message.idempotencyKey = "idem_" + nonce;
    message.createdAtUtc = QDateTime::currentDateTimeUtc().toString(Qt::ISODateWithMs);
    message.sourceApp = "omarchy-rocks";
    message.sourceAgent = "bezz";
    message.targetApp = selection.target;
    message.targetAgent = selection.target == "squircle" ? "nabu" : "co-drive";
    message.specialistIntent = "custom_review";
    message.intentBrief = "Inspect the selected range only. Rights pending. No transfer or execution.";
    message.playlist.id = "pl_" + hexDigest(*revision);
    message.playlist.title = "Local review";
    message.playlist.itemCount = 1;
    message.playlist.totalBytes = source.bytes;
    message.playlist.items.append(item);
    const auto bytes = message.canonicalJsonBytes();
    if (bytes.isEmpty() || bytes.size() > kPlaylistHandoffMaxBytes)
        return std::nullopt;
    error.clear();
    return Proposal{bytes, hexDigest(bytes), message.playlist.id, message.targetAgent};
}

bool savePrivate(const QString &directory, const Proposal &proposal, const LocalInput *inspected) {
    if (reviewBlocked() || proposal.canonical.isEmpty() || proposal.sha256 != hexDigest(proposal.canonical))
        return false;
    const Descriptor dir(openDirectory(directory));
    struct stat info {};
    if (dir.fd < 0 || ::fstat(dir.fd, &info) != 0 || info.st_uid != ::geteuid()
        || (info.st_mode & 0777) != 0700)
        return false;
    // No visible partial file and no replacement, even on a duplicate save.
    const Descriptor tmp(::openat(dir.fd, ".", O_TMPFILE | O_WRONLY | O_CLOEXEC, 0600));
    if (tmp.fd < 0 || ::fchmod(tmp.fd, 0600) != 0
        || ::write(tmp.fd, proposal.canonical.constData(), proposal.canonical.size()) != proposal.canonical.size()
        || ::fsync(tmp.fd) != 0)
        return false;
    const auto name = proposal.sha256.toLatin1() + ".json";
    const auto pinned = QByteArray("/proc/self/fd/") + QByteArray::number(tmp.fd);
    return (!inspected || inspected->unchanged()) && !reviewBlocked()
        && ::linkat(AT_FDCWD, pinned.constData(), dir.fd, name.constData(), AT_SYMLINK_FOLLOW) == 0;
}

namespace {

using OmarchyKit::Crypto::PlaylistHandoffV1;
using OmarchyKit::Crypto::kPlaylistHandoffMaxBytes;

// Preserve the raw item for revision matching. Text sanitization in the v1
// parser must never make a modified title match the original.
std::optional<PlaylistHandoffV1> readDraft(const QByteArray &bytes, QJsonObject &item) {
    if (bytes.isEmpty() || bytes.size() > kPlaylistHandoffMaxBytes)
        return std::nullopt;
    const auto doc = JcsCanonicalizer::parseStrictJson(bytes.startsWith("\xef\xbb\xbf") ? bytes.mid(3) : bytes);
    if (!doc || !doc->isObject())
        return std::nullopt;
    const auto draft = PlaylistHandoffV1::fromJson(doc->object());
    if (!draft || draft->specialistIntent != "custom_review" || draft->targetDestination
        || draft->handoverUri || draft->cubicleThreadId || draft->playlist.items.size() != 1)
        return std::nullopt;
    item = doc->object().value("playlist").toObject().value("items").toArray().first().toObject();
    return draft;
}

bool validOriginal(const PlaylistHandoffV1 &original, const QJsonObject &rawItem) {
    if (original.sourceApp != "omarchy-rocks" || original.sourceAgent != "bezz"
        || original.targetApp != "open-creator-studio" || original.targetAgent != "co-drive"
        || original.playlist.description || original.playlist.title != "Local review")
        return false;
    const auto &item = original.playlist.items.first();
    if (item.screeningMarkers || item.resolution || item.audioCodec || item.videoCodec
        || item.title != "Selection 1" || item.toJson() != rawItem || !item.inMs || !item.outMs
        || item.sizeBytes <= 0 || (item.mediaType != "audio" && item.mediaType != "video"))
        return false;
    const Selection selection{original.targetApp, *item.inMs, *item.outMs, item.screeningVerdict};
    const qint64 durationMs = std::llround(item.durationSec * 1000);
    if (!selection.valid() || *item.outMs > durationMs || item.durationSec != double(durationMs) / 1000)
        return false;
    const auto canonical = JcsCanonicalizer::canonicalize(rawItem);
    return canonical && original.playlist.id == "pl_" + hexDigest(*canonical);
}

} // namespace

std::optional<NoteMatch> checkNote(const QString &originalPath, const QByteArray &reply) {
    if (reviewBlocked() || !cleanPath(originalPath, true))
        return std::nullopt;
    QJsonObject returned;
    const auto response = readDraft(reply, returned);
    // Studio answers existing co-drive selections as Vela. This check only
    // matches local drafts. It grants no identity, trust or delivery status.
    if (!response || response->sourceApp != "open-creator-studio"
        || (response->sourceAgent != "vela" && response->sourceAgent != "co-drive")
        || response->targetApp != "omarchy-rocks" || response->targetAgent != "bezz")
        return std::nullopt;
    const auto &markers = response->playlist.items.first().screeningMarkers;
    if (!markers || markers->size() != 1)
        return std::nullopt;
    const auto &marker = markers->first();
    static const QRegularExpression markerId(QStringLiteral("\\Am_[0-9a-f]{32}\\z"));
    if (!markerId.match(marker.markerId).hasMatch() || marker.category != "review"
        || marker.verdict != "unreviewed" || marker.rangeEndMs || marker.note.trimmed().isEmpty())
        return std::nullopt;

    // Open the selected original after receiving the complete reply. No file
    // named by an inbound document is ever opened.
    LocalInput local;
    local.root = QFileInfo(originalPath).path();
    local.relative = QFileInfo(originalPath).fileName();
    struct stat before {}, after {};
    const Descriptor fd(openSource(local, before));
    if (fd.fd < 0 || before.st_size > kPlaylistHandoffMaxBytes)
        return std::nullopt;
    QFile input;
    if (!input.open(fd.fd, QIODevice::ReadOnly))
        return std::nullopt;
    const auto originalBytes = input.read(kPlaylistHandoffMaxBytes + 1);
    if (input.error() != QFileDevice::NoError || originalBytes.size() != before.st_size)
        return std::nullopt;

    QJsonObject selected;
    const auto original = readDraft(originalBytes, selected);
    returned.remove("screening_markers");
    if (!original || !validOriginal(*original, selected) || returned != selected
        || response->playlist.id != original->playlist.id || response->handoffId == original->handoffId
        || response->idempotencyKey == original->idempotencyKey)
        return std::nullopt;
    const auto &item = original->playlist.items.first();
    if (marker.positionMs < *item.inMs || marker.positionMs >= *item.outMs)
        return std::nullopt;
    const auto digest = response->sha256Hex();
    const Descriptor current(openSource(local, after));
    if (current.fd < 0 || !sameRevision(before, after) || !validDigest(digest) || reviewBlocked())
        return std::nullopt;
    return NoteMatch{digest, marker.positionMs};
}

} // namespace omarchy::bezz
