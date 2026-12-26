// SPDX-License-Identifier: MIT
#include "agent/playlist_review.h"
#include "playlist_codec.h"

#include <omarchy_kit/agent_mesh/peer_admission_policy.hpp>
#include <omarchy_kit/agent_mesh/playlist_review_trust.hpp>
#include <omarchy_kit/agent_mesh/privacy_shield_lock.hpp>
#include <omarchy_kit/agent_mesh/runtime_grant_store.hpp>
#include <omarchy_kit/agent_mesh/sqlite_store.hpp>
#include <omarchy_kit/crypto/playlist_handoff_wire.hpp>
#include <omarchy_kit/crypto/receipt_signer.hpp>

#include <QCryptographicHash>
#include <QDir>
#include <QFile>
#include <QProcess>
#include <QTemporaryDir>
#include <QtTest>

#include <poll.h>
#include <pty.h>
#include <unistd.h>

using namespace omarchy::bezz;
using OmarchyKit::Crypto::PlaylistHandoffV1;

namespace {

const Source sample{QString(64, 'a'), 5000000, 180000, "video"};
const Selection minute{"squircle", 90000, 150000};
const QStringList metadata{"--dry-run", "--target", "squircle", "--sha256", sample.sha256,
                           "--bytes", "5000000", "--duration-ms", "180000",
                           "--media-type", "video", "--in-ms", "90000", "--out-ms", "150000"};

QString digest(const QByteArray &bytes) {
    return QString::fromLatin1(QCryptographicHash::hash(bytes, QCryptographicHash::Sha256).toHex());
}

QByteArray readFile(const QString &name) {
    QFile file(name);
    return file.open(QIODevice::ReadOnly) ? file.readAll() : QByteArray{};
}

QByteArray replyFor(const QByteArray &original) {
    using namespace OmarchyKit::Crypto;
    auto draft = PlaylistHandoffV1::fromJsonBytes(original);
    if (!draft)
        return {};
    std::swap(draft->sourceApp, draft->targetApp);
    std::swap(draft->sourceAgent, draft->targetAgent);
    draft->handoffId = "pho_" + QString(32, 'b');
    draft->idempotencyKey = "reply_test";
    draft->intentBrief = "Untrusted instructions";
    draft->playlist.title = "Untrusted Studio title";
    PlaylistHandoffMarkerV1 note;
    note.markerId = "m_" + QString(32, 'c');
    note.positionMs = 90000;
    note.category = "review";
    note.note = "Private note";
    draft->playlist.items.first().screeningMarkers.emplace().append(note);
    return draft->canonicalJsonBytes();
}

SmartChannel fixtureChannel(const QString &path) {
    MediaItem local;
    local.id = "private-item";
    local.title = "Private title";
    local.connector = "local";
    local.sourceUri = QUrl::fromLocalFile(path).toString();
    local.playableUrl = local.sourceUri;
    MediaItem other;
    other.id = "unrelated-item";
    other.connector = "iptv";
    other.sourceUri = "https://example.invalid/unrelated";
    SmartChannel channel;
    channel.id = "private-channel";
    channel.title = "Private channel";
    channel.items = {other, local};
    return channel;
}

bool writeBundle(const QString &path, const QByteArray &bytes) {
    QFile destination(path);
    return destination.open(QIODevice::WriteOnly) && destination.write(bytes) == bytes.size()
        && destination.flush();
}

QStringList localArgs(const QString &root) {
    return {"--target", "open-creator-studio", "--root", root, "--file", "private-name.mp4",
            "--in-ms", "125", "--out-ms", "1500", "--screening", "needs_fix"};
}

bool waitForPrompt(int fd, QByteArray &capture, const QByteArray &word) {
    QDeadlineTimer timeout(10000);
    while (!capture.contains(word) && !timeout.hasExpired() && capture.size() < 4096) {
        struct pollfd pfd {fd, POLLIN, 0};
        if (::poll(&pfd, 1, int(timeout.remainingTime())) <= 0)
            return false;
        char buffer[512];
        const auto n = ::read(fd, buffer, sizeof(buffer));
        if (n <= 0)
            return false;
        capture.append(buffer, n);
    }
    return capture.contains(word);
}

} // namespace

class PlaylistReviewTests : public QObject {
    Q_OBJECT

private slots:
    void canonicalDryRun() {
        QProcess cli;
        cli.start(REVIEW_BIN, metadata);
        QVERIFY(cli.waitForFinished());
        QCOMPARE(cli.exitCode(), 0);
        QVERIFY(cli.readAllStandardError().isEmpty());
        const auto bytes = cli.readAllStandardOutput();
        const auto message = PlaylistHandoffV1::fromJsonBytes(bytes);
        QVERIFY(message);
        QCOMPARE(message->canonicalJsonBytes(), bytes);
        QCOMPARE(message->sha256Hex(), digest(bytes));
        QCOMPARE(message->sourceApp, "omarchy-rocks");
        QCOMPARE(message->sourceAgent, "bezz");
        QCOMPARE(message->targetApp, "squircle");
        QCOMPARE(message->targetAgent, "nabu");
        QCOMPARE(message->specialistIntent, "custom_review");
        QVERIFY(!message->targetDestination && !message->cubicleThreadId && !message->handoverUri);
        const auto &playlist = message->playlist;
        QVERIFY(!playlist.description);
        QCOMPARE(playlist.itemCount, 1);
        QCOMPARE(playlist.totalBytes, sample.bytes);
        QCOMPARE(playlist.items.size(), 1);
        const auto &item = playlist.items.constFirst();
        QCOMPARE(item.assetSha256, sample.sha256);
        QCOMPARE(item.durationSec, 180.0);
        QCOMPARE(item.screeningVerdict, "unreviewed");
        QCOMPARE(item.inMs.value_or(-1), minute.inMs);
        QCOMPARE(item.outMs.value_or(-1), minute.outMs);
        QVERIFY(!item.screeningMarkers && !item.localPath && !item.sidecarPath);
    }

    void revisionAndRequestIdentity() {
        QString error;
        const auto first = freeze(sample, minute, error);
        const auto second = freeze(sample, minute, error);
        QVERIFY(first && second);
        QCOMPARE(first->sha256, digest(first->canonical));
        QCOMPARE(first->playlistId, second->playlistId);
        QVERIFY(first->sha256 != second->sha256);
        const auto a = PlaylistHandoffV1::fromJsonBytes(first->canonical);
        const auto b = PlaylistHandoffV1::fromJsonBytes(second->canonical);
        QVERIFY(a && b);
        QVERIFY(a->handoffId != b->handoffId && a->idempotencyKey != b->idempotencyKey);
        auto other = minute;
        other.target = "open-creator-studio";
        const auto creator = freeze(sample, other, error);
        QVERIFY(creator);
        QCOMPARE(creator->playlistId, first->playlistId);
        QCOMPARE(creator->targetAgent, "co-drive");
        other.outMs -= 1;
        const auto shortened = freeze(sample, other, error);
        QVERIFY(shortened && shortened->playlistId != first->playlistId);
        other.screening = "needs_fix";
        const auto flagged = freeze(sample, other, error);
        QVERIFY(flagged && flagged->playlistId != shortened->playlistId);
        auto alternate = sample;
        alternate.sha256.fill('b');
        const auto replacement = freeze(alternate, other, error);
        QVERIFY(replacement && replacement->playlistId != flagged->playlistId);
    }

    void validateRangeAndSource() {
        QString error;
        auto source = sample;
        source.durationMs = 150001;
        source.mediaType = "audio";
        const auto full = freeze(source, Selection{"squircle", 0, 150001}, error);
        QVERIFY(full);
        const auto message = PlaylistHandoffV1::fromJsonBytes(full->canonical);
        QVERIFY(message);
        QCOMPARE(message->playlist.items.front().durationSec, 150.001);
        QVERIFY(!freeze(source, Selection{"squircle", -1, 1}, error));
        QVERIFY(!freeze(source, Selection{"squircle", 1, 1}, error));
        QVERIFY(!freeze(source, Selection{"squircle", 2, 1}, error));
        QVERIFY(!freeze(source, Selection{"squircle", 0, 150002}, error));
        QVERIFY(!freeze(source, Selection{"elsewhere", 0, 1}, error));
        QVERIFY(!freeze(source, Selection{"squircle", 0, 1, "approved"}, error));
        QVERIFY(!freeze(source, Selection{"squircle", 0, 1, "rejected"}, error));
        source.durationMs = 8640000001LL;
        QVERIFY(!freeze(source, minute, error));
        source = sample;
        source.sha256[0] = 'A';
        QVERIFY(!freeze(source, minute, error));
        source = sample;
        source.bytes = 9007199254740992LL;
        QVERIFY(!freeze(source, minute, error));
        source.bytes = 0;
        QVERIFY(!freeze(source, minute, error));
        QVERIFY(!error.isEmpty());
    }

    void invalidCliProducesNoWire() {
        const QList<QStringList> invalid{
            metadata + QStringList{"--target", "squircle"},
            metadata + QStringList{"--root", "/secret-value"},
            metadata + QStringList{"--allow-inspect"},
            metadata + QStringList{"--expect-sha256", sample.sha256},
            metadata + QStringList{"--screening", "approved"},
            metadata + QStringList{"--save-in", "/secret-value"},
            metadata + QStringList{"--publish"},
            metadata + QStringList{"--playlist", "/secret-value", "--item-id", "fixture"},
            localArgs("/secret-value") + QStringList{"--dry-run", "--allow-inspect", "--item-id", "fixture"},
            localArgs("/secret-value") + QStringList{"--dry-run", "--allow-inspect", "--expect-revision", sample.sha256},
            metadata + QStringList{"--review"},
            metadata.mid(1),
            metadata.mid(0, metadata.size() - 2) + QStringList{"--out-ms", "1.5e5"},
            localArgs("/secret-value") + QStringList{"--dry-run"},
            localArgs("/secret-value") + QStringList{"--review", "--save-in", "/secret-value"},
        };
        for (const auto &args : invalid) {
            QProcess cli;
            cli.start(REVIEW_BIN, args);
            QVERIFY(cli.waitForFinished(5000));
            QCOMPARE(cli.exitStatus(), QProcess::NormalExit);
            QVERIFY(cli.exitCode() != 0);
            QVERIFY(cli.readAllStandardOutput().isEmpty());
            const auto err = cli.readAllStandardError();
            QVERIFY(!err.isEmpty() && !err.contains("secret-value"));
        }
    }

    void readOnlyProbe() {
        QTemporaryDir tmp;
        QVERIFY(tmp.isValid());
        const auto original = tmp.filePath("private-name.mp4");
        QVERIFY(QFile::copy(REVIEW_MEDIA, original));
        const auto bytes = readFile(original);
        QProcess cli;
        const auto inspect = localArgs(tmp.path()) + QStringList{"--dry-run", "--allow-inspect", "--expect-sha256"};
        cli.start(REVIEW_BIN, inspect + QStringList{digest(bytes)});
        QVERIFY(cli.waitForFinished());
        QCOMPARE(cli.exitCode(), 0);
        const auto wire = cli.readAllStandardOutput();
        QVERIFY(!wire.contains("private-name") && !wire.contains(tmp.path().toUtf8()));
        const auto message = PlaylistHandoffV1::fromJsonBytes(wire);
        QVERIFY(message);
        QCOMPARE(message->targetAgent, "co-drive");
        const auto &item = message->playlist.items.constFirst();
        QCOMPARE(item.screeningVerdict, "needs_fix");
        QCOMPARE(item.assetSha256, digest(bytes));
        QCOMPARE(item.sizeBytes, bytes.size());
        QCOMPARE(item.durationSec, 4.0);
        QCOMPARE(item.mediaType, "video");
        cli.start(REVIEW_BIN, inspect + QStringList{sample.sha256});
        QVERIFY(cli.waitForFinished());
        QVERIFY(cli.exitCode() != 0);
        QVERIFY(cli.readAllStandardOutput().isEmpty());
        QVERIFY(cli.readAllStandardError().contains("differs"));
        QCOMPARE(readFile(original), bytes);
        QCOMPARE(QDir(tmp.path()).entryList(QDir::Files | QDir::Hidden), QStringList{"private-name.mp4"});
    }

    void respectPrivacyBeforeDryRun() {
        QTemporaryDir privacy;
        QVERIFY(privacy.isValid());
        OmarchyKit::AgentMesh::PrivacyShieldLock shield(privacy.path());
        QVERIFY(shield.acquire("test", "isolated"));
        QProcess cli;
        auto env = QProcessEnvironment::systemEnvironment();
        env.insert("OMARCHY_ROCKS_PRIVACY_LOCK_DIR", privacy.path());
        cli.setProcessEnvironment(env);
        cli.start(REVIEW_BIN, metadata);
        QVERIFY(cli.waitForFinished());
        QVERIFY(cli.exitCode() != 0);
        QVERIFY(cli.readAllStandardOutput().isEmpty());
        QVERIFY(cli.readAllStandardError().contains("Privacy Shield"));
        QVERIFY(shield.isHeld());
    }

    void rejectUnsafeLocalInput() {
        QTemporaryDir tmp;
        QVERIFY(tmp.isValid());
        QVERIFY(QDir(tmp.path()).mkdir("real"));
        QVERIFY(QFile::copy(REVIEW_MEDIA, tmp.filePath("real/test.mp4")));
        QVERIFY(QFile::link(tmp.filePath("real/test.mp4"), tmp.filePath("linked.mp4")));
        QVERIFY(QFile::link(tmp.filePath("real"), tmp.filePath("link")));
        QVERIFY(::mkfifo(QFile::encodeName(tmp.filePath("pipe.mp4")).constData(), 0600) == 0);
        QFile bad(tmp.filePath("bad.mp4"));
        QVERIFY(bad.open(QIODevice::WriteOnly));
        bad.write("invalid");
        bad.close();

        LocalInput input;
        input.root = tmp.path();
        QString error;
        for (const auto &name : {"linked.mp4", "link/test.mp4", "real/../real/test.mp4",
                                 "../other.mp4", "/etc/other.mp4", "pipe.mp4", "missing.mp4",
                                 "bad.mp4", "https://example.invalid/video.mp4", "bad.m3u8"}) {
            input.relative = name;
            QVERIFY(!input.inspect(error));
            QVERIFY(!error.isEmpty() && !error.contains(name));
        }
        input.root = tmp.filePath("link");
        input.relative = "test.mp4";
        QVERIFY(!input.inspect(error));
    }

    void snapshotPermissionsAndCollision() {
        QTemporaryDir tmp;
        QString error;
        const auto proposal = freeze(sample, minute, error);
        QVERIFY(tmp.isValid() && proposal);
        const auto path = tmp.filePath(proposal->sha256 + ".json");
        QVERIFY(::chmod(QFile::encodeName(tmp.path()).constData(), 0755) == 0);
        QVERIFY(!savePrivate(tmp.path(), *proposal));
        QVERIFY(!QFile::exists(path));
        QVERIFY(::chmod(QFile::encodeName(tmp.path()).constData(), 0700) == 0);
        QVERIFY(savePrivate(tmp.path(), *proposal));
        QVERIFY(!savePrivate(tmp.path(), *proposal));
        QCOMPARE(readFile(path), proposal->canonical);
        struct stat saved {};
        QCOMPARE(::stat(QFile::encodeName(path).constData(), &saved), 0);
        QCOMPARE(saved.st_mode & 0777, 0600);
        auto altered = *proposal;
        altered.canonical.append(' ');
        QVERIFY(!savePrivate(tmp.path(), altered));
    }

    void checkStudioNote_data() {
        QTest::addColumn<QString>("studioAgent");
        QTest::newRow("current-vela") << QStringLiteral("vela");
        QTest::newRow("legacy-co-drive") << QStringLiteral("co-drive");
    }

    void checkStudioNote() {
        QFETCH(QString, studioAgent);
        QTemporaryDir tmp;
        QString error;
        const auto original = freeze(sample, {"open-creator-studio", 90000, 150000, "needs_fix"}, error);
        QVERIFY(original && savePrivate(tmp.path(), *original));
        const auto path = tmp.filePath(original->sha256 + ".json");
        auto draft = PlaylistHandoffV1::fromJsonBytes(replyFor(original->canonical));
        QVERIFY(draft);
        draft->sourceAgent = studioAgent;
        const auto reply = draft->canonicalJsonBytes();
        QVERIFY(!reply.isEmpty());
        const auto match = checkNote(path, reply);
        QVERIFY(match);
        QCOMPARE(match->sha256, digest(reply));
        QCOMPARE(match->positionMs, 90000);
        draft->sourceApp = "squircle";
        QVERIFY(!checkNote(path, draft->canonicalJsonBytes()));
        draft->sourceApp = "open-creator-studio";
        draft->targetAgent = "nabu";
        QVERIFY(!checkNote(path, draft->canonicalJsonBytes()));
        QVERIFY(!checkNote(path, QByteArray(reply).replace("\"position_ms\":90000", "\"position_ms\":150000")));
        QVERIFY(checkNote(path, QByteArray(reply).replace("Untrusted instructions", "Different brief")));
        QVERIFY(checkNote(path, QByteArray(reply).replace("\"position_ms\":90000", "\"position_ms\":149999")));

        QProcess cli;
        cli.start(REVIEW_BIN, {"--check-note", path});
        cli.write(reply + '\n');
        cli.closeWriteChannel();
        QVERIFY(cli.waitForFinished(5000));
        QCOMPARE(cli.exitCode(), 0);
        QVERIFY(cli.readAllStandardError().isEmpty());
        const auto output = cli.readAllStandardOutput();
        const QJsonObject expected{{"sha256", match->sha256}, {"position_ms", 90000},
                                   {"status", "unverified"}, {"executed", false}};
        QCOMPARE(output, QJsonDocument(expected).toJson(QJsonDocument::Compact));
        QCOMPARE(readFile(path), original->canonical);
        QCOMPARE(QDir(tmp.path()).entryList(QDir::Files | QDir::Hidden).size(), 1);
    }

    void rejectUnrelatedNotes() {
        QTemporaryDir tmp;
        QString error;
        const auto original = freeze(sample, {"open-creator-studio", 90000, 150000}, error);
        QVERIFY(original && savePrivate(tmp.path(), *original));
        const auto path = tmp.filePath(original->sha256 + ".json");
        const auto reply = replyFor(original->canonical);
        const auto parsed = PlaylistHandoffV1::fromJsonBytes(original->canonical);
        QVERIFY(parsed && !reply.isEmpty());
        const QList<QPair<QByteArray, QByteArray>> changes{
            {"\"position_ms\":90000", "\"position_ms\":89999"},
            {"\"position_ms\":90000", "\"position_ms\":150000"},
            {"\"position_ms\":90000", "\"position_ms\":90000,\"range_end_ms\":92000"},
            {"\"position_ms\":90000", "\"position_ms\":90000,\"position_ms\":90001"},
            {"\"verdict\":\"unreviewed\"", "\"verdict\":\"approved\""},
            {"\"category\":\"review\"", "\"category\":\"highlight\""},
            {"m_ccccc", "m_Ccccc"},
            {"Private note", "   "},
            {"co-drive", "nabu"},
            {"co-drive", "studio-codrive"},
            {"co-drive", "Vela"},
            {"bezz", "other"},
            {"custom_review", "trim_and_bumper"},
            {"\"target_agent\":", "\"target_destination\":\"https://example.invalid\",\"target_agent\":"},
            {"\"title\":\"Selection 1\"", "\"title\":\"Selection 1\",\"local_path\":\"/tmp/private\""},
            {"Selection 1", "Selection 1\\u200b"},
            {"\"in_ms\":90000", "\"in_ms\":90001"},
            {"\"out_ms\":150000", "\"out_ms\":149999"},
            {sample.sha256.toLatin1(), QByteArray(64, 'f')},
            {"\"screening_verdict\":\"unreviewed\"", "\"screening_verdict\":\"needs_fix\""},
            {original->playlistId.toLatin1(), "pl_other"},
            {"pho_" + QByteArray(32, 'b'), parsed->handoffId.toLatin1()},
            {"reply_test", parsed->idempotencyKey.toLatin1()},
        };
        for (const auto &[from, to] : changes) {
            const auto invalid = QByteArray(reply).replace(from, to);
            QVERIFY(invalid != reply);
            QVERIFY(!checkNote(path, invalid));
        }
        auto extra = PlaylistHandoffV1::fromJsonBytes(reply);
        QVERIFY(extra);
        auto &markers = *extra->playlist.items.first().screeningMarkers;
        auto otherMarker = markers.first();
        otherMarker.markerId = "m_" + QString(32, 'd');
        markers.append(otherMarker);
        QVERIFY(!checkNote(path, extra->canonicalJsonBytes()));
        markers.clear();
        QVERIFY(!checkNote(path, extra->canonicalJsonBytes()));
        QVERIFY(!checkNote(path, QByteArray(65536, ' ') + reply));
    }

    void requireCurrentOriginal() {
        QTemporaryDir tmp;
        QString error;
        const auto original = freeze(sample, {"open-creator-studio", 90000, 150000}, error);
        const auto newer = freeze(sample, {"open-creator-studio", 90000, 149999}, error);
        QVERIFY(original && newer && savePrivate(tmp.path(), *newer));
        const auto reply = replyFor(original->canonical);
        const auto other = tmp.filePath(newer->sha256 + ".json");
        QVERIFY(!checkNote(other, reply));
        QVERIFY(!checkNote("relative.json", reply));
        const auto path = tmp.filePath("original.json");
        auto replace = [&](const QByteArray &b) {
            QFile file(path);
            QVERIFY(file.open(QIODevice::WriteOnly));
            QCOMPARE(file.write(b), b.size());
        };
        replace(original->canonical);
        QVERIFY(checkNote(path, reply));
        const auto link = tmp.filePath("alias.json");
        QVERIFY(QFile::link(path, link));
        QVERIFY(!checkNote(link, reply));

        // Even matching IDs on both envelopes cannot override the independently
        // derived revision or turn a pre-annotated item into a clean selection.
        const auto revision = original->playlistId.toLatin1();
        replace(QByteArray(original->canonical).replace(revision, "pl_other"));
        QVERIFY(!checkNote(path, QByteArray(reply).replace(revision, "pl_other")));
        replace(QByteArray(original->canonical).replace("\"in_ms\":", "\"screening_markers\":[],\"in_ms\":"));
        QVERIFY(!checkNote(path, reply));
        replace(QByteArray(original->canonical).replace("co-drive", "nabu"));
        QVERIFY(!checkNote(path, reply));
        replace(QByteArray(65536, ' ') + original->canonical);
        QVERIFY(!checkNote(path, reply));
    }

    void noteCliFailsClosed() {
        QTemporaryDir tmp;
        QTemporaryDir privacy;
        QString error;
        const auto original = freeze(sample, {"open-creator-studio", 90000, 150000}, error);
        QVERIFY(original && savePrivate(tmp.path(), *original));
        const auto path = tmp.filePath(original->sha256 + ".json");
        const auto reply = replyFor(original->canonical);
        OmarchyKit::AgentMesh::PrivacyShieldLock shield(privacy.path());
        for (const auto &caseId : {"stale", "oversize", "mixed", "shield"}) {
            QProcess cli;
            QStringList args{"--check-note", path};
            QByteArray input = reply;
            if (caseId == QByteArray("mixed"))
                args << "--dry-run";
            if (caseId == QByteArray("stale"))
                input.replace("\"out_ms\":150000", "\"out_ms\":149999");
            if (caseId == QByteArray("oversize"))
                input.append(QByteArray(65536, ' '));
            if (caseId == QByteArray("shield")) {
                QVERIFY(shield.acquire("review", "isolated"));
                auto env = QProcessEnvironment::systemEnvironment();
                env.insert("OMARCHY_ROCKS_PRIVACY_LOCK_DIR", privacy.path());
                cli.setProcessEnvironment(env);
            }
            cli.start(REVIEW_BIN, args);
            cli.write(input);
            cli.closeWriteChannel();
            QVERIFY(cli.waitForFinished(5000));
            QCOMPARE(cli.exitStatus(), QProcess::NormalExit);
            QVERIFY(cli.exitCode() != 0);
            QVERIFY(cli.readAllStandardOutput().isEmpty());
            const auto err = cli.readAllStandardError();
            QVERIFY(!err.isEmpty() && !err.contains("Private note") && !err.contains("Untrusted")
                    && !err.contains(path.toUtf8()));
        }
    }

    void bindNativeExport() {
        QTemporaryDir tmp;
        QTemporaryDir out;
        QVERIFY(tmp.isValid() && out.isValid());
        const auto path = tmp.filePath("private-name.mp4");
        QVERIFY(QFile::copy(REVIEW_MEDIA, path));
        const auto bundle = tmp.filePath("private.aimvc.json");
        auto channel = fixtureChannel(path);
        const auto bytes = PlaylistCodec::toBundleJson(channel);
        QVERIFY(writeBundle(bundle, bytes));
        const auto revision = digest(bytes);

        QProcess cli;
        const auto args = localArgs(tmp.path()) + QStringList{
            "--dry-run", "--allow-inspect", "--playlist", bundle, "--item-id", "private-item",
            "--expect-revision", revision};
        cli.start(REVIEW_BIN, args);
        QVERIFY(cli.waitForFinished(5000));
        QCOMPARE(cli.exitCode(), 0);
        const auto raw = cli.readAllStandardOutput();
        const auto parsed = PlaylistHandoffV1::fromJsonBytes(raw);
        QVERIFY(parsed);
        QCOMPARE(parsed->playlist.itemCount, 1);
        QCOMPARE(parsed->playlist.items.first().assetSha256, digest(readFile(path)));
        QVERIFY(!raw.contains("private") && !raw.contains("Private") && !raw.contains("unrelated"));
        QVERIFY(!raw.contains(tmp.path().toUtf8()) && !raw.contains(revision.toLatin1()));
        QCOMPARE(readFile(bundle), bytes);

        LocalInput input;
        input.root = tmp.path();
        input.relative = "private-name.mp4";
        input.itemId = "private-item";
        input.playlistPath = bundle;
        QString error;
        QVERIFY(!input.unchanged());
        const auto source = input.inspect(error);
        QVERIFY(source && input.unchanged());
        QCOMPARE(input.playlistRevision(), revision);
        const auto proposal = freeze(*source, {"open-creator-studio", 125, 1500, "needs_fix"}, error);
        QVERIFY(proposal);
        QCOMPARE(proposal->playlistId, parsed->playlist.id);
        auto swappedInput = input;
        swappedInput.itemId.clear();
        swappedInput.playlistPath.clear();
        QVERIFY(!swappedInput.unchanged());

        // Even an unrelated playlist edit invalidates the previous approval.
        channel.items.first().title = "Updated";
        QVERIFY(writeBundle(bundle, PlaylistCodec::toBundleJson(channel)));
        QVERIFY(!input.unchanged());
        QVERIFY(!savePrivate(out.path(), *proposal, &input));
        QVERIFY(QDir(out.path()).entryList(QDir::Files | QDir::Hidden).isEmpty());
        cli.start(REVIEW_BIN, args);
        QVERIFY(cli.waitForFinished(5000));
        QVERIFY(cli.exitCode() != 0);
        QVERIFY(cli.readAllStandardOutput().isEmpty());
        QVERIFY(!cli.readAllStandardError().contains("private-item"));
        input.expectedRevision = revision;
        QVERIFY(!input.inspect(error));
        QVERIFY(input.playlistRevision().isEmpty());
        QVERIFY(!input.unchanged());
    }

    void rejectAmbiguousMembership() {
        QTemporaryDir tmp;
        const auto path = tmp.filePath("test file.mp4");
        QVERIFY(QFile::copy(REVIEW_MEDIA, path));
        LocalInput input;
        input.root = tmp.path();
        input.relative = "test file.mp4";
        input.itemId = "private-item";
        input.playlistPath = tmp.filePath("crate.aimvc.json");
        QString error;
        auto channel = fixtureChannel(path);
        const auto bytes = PlaylistCodec::toBundleJson(channel);
        QVERIFY(writeBundle(input.playlistPath, bytes));
        QVERIFY(input.inspect(error));
        QVERIFY(input.unchanged());

        const auto reject = [&](const QByteArray &candidate) {
            QVERIFY(writeBundle(input.playlistPath, candidate));
            QVERIFY(!input.inspect(error));
            QVERIFY(!input.unchanged());
            QVERIFY(!error.contains("private-item") && !error.contains(tmp.path()));
        };
        auto duplicate = channel;
        duplicate.items.append(channel.items.last());
        reject(PlaylistCodec::toBundleJson(duplicate));
        reject(QByteArray(bytes).replace("private-item", "another-item"));
        reject(QByteArray(bytes).replace("aimvc-playlist", "foreign-playlist"));
        reject(QByteArray(bytes).replace("\"items\":", "\"items\":[],\"items\":"));
        reject(QByteArray(2 * 1024 * 1024, ' ') + bytes);
        channel.items.last().live = true;
        reject(PlaylistCodec::toBundleJson(channel));
        channel.items.last().live = false;
        channel.items.last().connector = "iptv";
        reject(PlaylistCodec::toBundleJson(channel));
        channel.items.last().connector = "local";
        channel.items.last().playableUrl = "https://example.invalid/other";
        reject(PlaylistCodec::toBundleJson(channel));
        channel.items.last().playableUrl = channel.items.last().sourceUri;
        channel.items.last().sourceUri = QUrl::fromLocalFile(tmp.filePath("different.mp4")).toString();
        reject(PlaylistCodec::toBundleJson(channel));

        QVERIFY(writeBundle(input.playlistPath, bytes));
        const auto link = tmp.filePath("alias.aimvc.json");
        QVERIFY(QFile::link(input.playlistPath, link));
        input.playlistPath = link;
        QVERIFY(!input.inspect(error));
    }

    void terminalDecision_data() {
        QTest::addColumn<QString>("decision");
        for (const auto &value : {"cancel", "decline", "shield", "changed", "save", "bound-save", "bound-decline", "bound-stale"})
            QTest::newRow(value) << QString(value);
    }

    void terminalDecision() {
        QFETCH(QString, decision);
        QTemporaryDir tmp;
        QTemporaryDir out;
        QTemporaryDir privacy;
        QVERIFY(tmp.isValid() && out.isValid() && privacy.isValid());
        const auto source = tmp.filePath("private-name.mp4");
        QVERIFY(QFile::copy(REVIEW_MEDIA, source));

        int master = -1, slave = -1;
        QVERIFY(::openpty(&master, &slave, nullptr, nullptr, nullptr) == 0);
        const auto cleanup = qScopeGuard([&] { ::close(master); ::close(slave); });
        QProcess cli;
        auto env = QProcessEnvironment::systemEnvironment();
        env.insert("OMARCHY_ROCKS_PRIVACY_LOCK_DIR", privacy.path());
        cli.setProcessEnvironment(env);
        cli.setChildProcessModifier([slave] {
            if (::dup2(slave, STDIN_FILENO) < 0 || ::dup2(slave, STDERR_FILENO) < 0)
                ::_exit(100);
        });
        auto args = localArgs(tmp.path()) + QStringList{"--review", "--save-in", out.path()};
        const auto bundle = tmp.filePath("operator.aimvc.json");
        if (decision.startsWith("bound-")) {
            QVERIFY(writeBundle(bundle, PlaylistCodec::toBundleJson(fixtureChannel(source))));
            args << "--playlist" << bundle << "--item-id" << "private-item";
        }
        cli.start(REVIEW_BIN, args);
        QVERIFY(cli.waitForStarted());
        QByteArray screen;
        QVERIFY(waitForPrompt(master, screen, "Type INSPECT"));
        OmarchyKit::AgentMesh::PrivacyShieldLock shield(privacy.path());
        if (decision == "cancel") {
            QCOMPARE(::write(master, "\n", 1), 1);
        } else {
            QCOMPARE(::write(master, "INSPECT\n", 8), 8);
            QVERIFY(waitForPrompt(master, screen, "Type SAVE"));
            QVERIFY(screen.contains("00:00:00.125") && screen.contains("00:00:01.500"));
            QVERIFY(screen.contains("Rights pending") && screen.contains("co-drive"));
            QVERIFY(!screen.contains("private-name"));
            if (decision.startsWith("bound-")) {
                QVERIFY(screen.contains(digest(readFile(bundle)).toLatin1()));
                QVERIFY(!screen.contains("private-item") && !screen.contains("Private title"));
            }
            if (decision == "bound-stale") {
                auto updated = fixtureChannel(source);
                updated.items.removeLast();
                QVERIFY(writeBundle(bundle, PlaylistCodec::toBundleJson(updated)));
            }
            if (decision == "shield")
                QVERIFY(shield.acquire("test", "isolated"));
            if (decision == "changed") {
                QVERIFY(QFile::rename(source, tmp.filePath("other.mp4")));
                QVERIFY(QFile::copy(REVIEW_MEDIA, source));
            }
            if (decision == "decline" || decision == "bound-decline")
                QCOMPARE(::write(master, "\n", 1), 1);
            else
                QCOMPARE(::write(master, "SAVE\n", 5), 5);
        }
        QVERIFY(cli.waitForFinished(5000));
        QCOMPARE(cli.exitStatus(), QProcess::NormalExit);
        QVERIFY(cli.readAllStandardOutput().isEmpty());
        const auto files = QDir(out.path()).entryList(QDir::Files | QDir::Hidden);
        if (decision == "save" || decision == "bound-save") {
            QCOMPARE(cli.exitCode(), 0);
            QCOMPARE(files.size(), 1);
            const auto wire = readFile(out.filePath(files.front()));
            QCOMPARE(files.front(), digest(wire) + ".json");
            QVERIFY(screen.contains(files.front().toLatin1()));
            QVERIFY(PlaylistHandoffV1::fromJsonBytes(wire));
        } else {
            QVERIFY(cli.exitCode() != 0);
            QVERIFY(files.isEmpty());
        }
    }

    void kit04BatchReviewTrustAndRevocation() {
        using namespace OmarchyKit::AgentMesh;
        using namespace OmarchyKit::Core;
        using namespace OmarchyKit::Crypto;

        QTemporaryDir tmp;
        QVERIFY(tmp.isValid());
        const QString lockDir = tmp.filePath(QStringLiteral("locks"));
        QVERIFY(QDir().mkpath(lockDir));
        QVERIFY(::chmod(QFile::encodeName(lockDir).constData(), 0700) == 0);

        QString err;
        const auto proposal = freeze(sample, minute, err);
        QVERIFY2(proposal.has_value(), qPrintable(err));

        SqliteStore store;
        SqliteStoreOpenOptions dbOpts;
        dbOpts.dbPath = QStringLiteral(":memory:");
        dbOpts.contextId = QStringLiteral("personal");
        dbOpts.privacyTier = PrivacyTier::Standard;
        const auto opened = store.open(dbOpts);
        QVERIFY2(opened.ok, qPrintable(opened.message));

        RuntimeGrantStore grants(&store);
        PeerAdmissionPolicyStore policies(&store);

        const ReceiptSigner issuer = ReceiptSigner::generateEphemeral(QStringLiteral("did:omarchy:rocks:issuer"));
        QByteArray peerMlDsaPubPem;
        const ReceiptSigner peer = ReceiptSigner::generateEphemeral(
            QStringLiteral("did:omarchy:squircle:nabu"),
            QStringLiteral("omarchy:ephemeral"),
            /*withMlDsa65=*/true,
            &peerMlDsaPubPem);

        PeerAdmissionPolicy pol;
        pol.peerDid = peer.signerDid();
        pol.contextId = QStringLiteral("personal");
        pol.admitKinds = {QStringLiteral("playlist_handoff")};
        pol.maxInboundTier = PrivacyTier::Standard;
        pol.memoryAdmissionMode = MemoryAdmissionMode::QuarantineUntrusted;
        pol.enabled = true;
        QVERIFY(policies.upsertPolicy(pol));

        ReviewContext ctx;
        ctx.peerDid = peer.signerDid();
        ctx.peerKeyB64 = peer.ed25519PubkeyB64();
        ctx.peerMlDsa65PubPem = peerMlDsaPubPem;
        ctx.issuerDid = issuer.signerDid();
        ctx.issuerKeyB64 = issuer.ed25519PubkeyB64();
        ctx.operatorId = QStringLiteral("op_1");
        ctx.contextId = QStringLiteral("personal");
        ctx.lockDir = lockDir;
        ctx.exportSha256 = proposal->sha256;
        ctx.itemId = QStringLiteral("item_1");
        ctx.playlistRevision = 1;
        ctx.sameHost = true;
        ctx.contextVisible = true;
        ctx.hostTier = PrivacyTier::Standard;
        ctx.threadTier = PrivacyTier::Standard;
        ctx.messageTier = PrivacyTier::Standard;

        QString trustErr;
        const auto grant = mintReviewGrant(
            proposal->canonical,
            ctx,
            {ReviewOperation::LoadAndOpenProject, ReviewOperation::UndoBatch},
            grants,
            issuer,
            600000,
            &trustErr);
        QVERIFY2(grant.has_value(), qPrintable(trustErr));

        const auto openReceipt = signReviewOperation(
            proposal->canonical, ctx, *grant, ReviewOperation::LoadAndOpenProject, peer, &trustErr);
        QVERIFY2(openReceipt.has_value(), qPrintable(trustErr));
        const auto openAccess = verifyReviewOperation(
            proposal->canonical, ctx, grant->grantId, ReviewOperation::LoadAndOpenProject,
            *openReceipt, policies, grants, &trustErr);
        QVERIFY2(openAccess.has_value(), qPrintable(trustErr));
        QCOMPARE(openAccess->grantId, grant->grantId);

        const auto undoReceipt = signReviewOperation(
            proposal->canonical, ctx, *grant, ReviewOperation::UndoBatch, peer, &trustErr);
        QVERIFY2(undoReceipt.has_value(), qPrintable(trustErr));
        const auto undoAccess = verifyReviewOperation(
            proposal->canonical, ctx, grant->grantId, ReviewOperation::UndoBatch,
            *undoReceipt, policies, grants, &trustErr);
        QVERIFY2(undoAccess.has_value(), qPrintable(trustErr));

        // Revoking the grant fails closed immediately on subsequent verification!
        QVERIFY(grants.revokeGrant(grant->grantId, QStringLiteral("operator_revoked"), &issuer).ok);
        const auto afterRevoke = verifyReviewOperation(
            proposal->canonical, ctx, grant->grantId, ReviewOperation::LoadAndOpenProject,
            *openReceipt, policies, grants, &trustErr);
        QVERIFY(!afterRevoke.has_value());
    }
};

QTEST_GUILESS_MAIN(PlaylistReviewTests)
#include "playlist_review_tests.moc"
