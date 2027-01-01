#include <QAudioBuffer>
#include <QAudioFormat>
#include <QDir>
#include <QDirIterator>
#include <QEventLoop>
#include <QFile>
#include <QHostAddress>
#include <QJsonArray>
#include <cmath>
#include <limits>
#include <QJsonDocument>
#include <QJsonObject>
#include <QLocalServer>
#include <QLocalSocket>
#include <QNetworkAccessManager>
#include <QNetworkReply>
#include <QNetworkRequest>
#include <QProcess>
#include <QQmlApplicationEngine>
#include <QQmlContext>
#include <QQuickItem>
#include <QQuickStyle>
#include <QQuickWindow>
#include <QRegularExpression>
#include <QStandardPaths>
#include <QTcpServer>
#include <QTcpSocket>
#include <QTemporaryDir>
#include <QThread>
#include <QtTest>
#include <atomic>
#include <csignal>
#include <fcntl.h>
#include <memory>
#include <sys/file.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <unistd.h>
#include <vector>

#include "agent/acp_client.h"
#include "agent/bezz_controller.h"
#include "agent/cli_agent_client.h"
#include "agent/consent_store.h"
#include "agent/mcp_loopback.h"
#include "agent/omarchy_host_probe.h"
#include "backend.h"
#include "cast/cast_manager.h"
#include "cast/cast_protocols.h"
#include "cast/cast_relay_server.h"
#include "cast/qr_matrix.h"
#include "connectors/content_connector.h"
#include "daemon/rocks_daemon.h"
#include "hls_live_edge_proxy.h"
#include "linked_playlist_manager.h"
#include "local_vault_manager.h"
#include "vault_stream_proxy.h"
#include "omarchy_kit/agent_mesh/acp_server.hpp"
#include "omarchy_kit/agent_mesh/action_gate.hpp"
#include "omarchy_kit/agent_mesh/agents_dir_projection.hpp"
#include "omarchy_kit/agent_mesh/mcp_server.hpp"
#include "omarchy_kit/agent_mesh/privacy_shield_lock.hpp"
#include "omarchy_kit/agent_mesh/runtime_grant_store.hpp"
#include "omarchy_kit/core/fs_util.hpp"
#include "omarchy_kit/core/peer_provenance.hpp"
#include "omarchy_kit/core/posix_listen_fds.hpp"
#include "omarchy_kit/core/unix_json_rpc_transport.hpp"
#include "omarchy_kit/crypto/jcs_canonicalizer.hpp"
#include "omarchy_kit/crypto/pqc_primitives.hpp"
#include "omarchy_kit/crypto/media_companion_wire.hpp"
#include "omarchy_kit/crypto/receipt_signer.hpp"
#include "platform/audio_meter.h"
#include "platform/desktop_window_controller.h"
#include "playlist_codec.h"
#include "playlist_hub_client.h"
#include "playlist_items_model.h"
#include "preroll_catalog.h"
#include "platform/fs_util.h"
#include "platform/device_identity.h"
#include "platform/fractal_backdrop.h"
#include "platform/waving_flag.h"
#include "platform/idle_inhibitor.h"
#include "platform/mpris_service.h"
#include "platform/single_instance.h"
#include "platform/skin_manager.h"
#include "upload/creator_upload_manager.h"
#include "platform/theme.h"
#include "platform/translator.h"

namespace {

bool write(const QString &path, const QByteArray &contents) {
    QFile file(path);
    return file.open(QIODevice::WriteOnly) && file.write(contents) == contents.size();
}

int lines(const QString &path) {
    QFile file(path);
    return file.open(QIODevice::ReadOnly) ? file.readAll().count('\n') : 0;
}

QQuickItem *item(QQuickItem *from, const QString &name) {
    for (auto *child : from->childItems()) {
        if (child->objectName() == name)
            return child;
        if (auto *found = item(child, name))
            return found;
    }
    return nullptr;
}

QString fakeHyprctl(const QString &directory) {
    const QString command = directory + "/hyprctl";
    write(command, "#!/bin/bash\necho >> '" + directory.toUtf8() + "/calls'\ncat '" + directory.toUtf8()
                       + "/response.json'\n");
    QFile::setPermissions(command, QFile::ReadOwner | QFile::WriteOwner | QFile::ExeOwner);
    return command;
}

QJsonObject readCatalog(const QString &path) {
    QFile file(path);
    return file.open(QIODevice::ReadOnly) ? QJsonDocument::fromJson(file.readAll()).object() : QJsonObject();
}

QStringList placeholders(const QString &text) {
    static const QRegularExpression placeholder("%L?(?:[1-9][0-9]?|n)");
    QStringList found;
    for (auto it = placeholder.globalMatch(text); it.hasNext();)
        found << it.next().captured();
    found.sort();
    return found;
}

QMap<QString, bool> translatables(const QString &folder, QStringList *problems) {
    QMap<QString, bool> found;
    QDirIterator it(folder, {"*.qml", "*.js", "*.cpp", "*.h"}, QDir::Files, QDirIterator::Subdirectories);
    while (it.hasNext()) {
        const QFileInfo info(it.next());
        QFile file(info.filePath());
        if (!file.open(QIODevice::ReadOnly))
            continue;
        const QString code = QString::fromUtf8(file.readAll());
        qsizetype i = 0;
        auto literal = [&](QString *text) {
            const QChar quote = code[i++];
            for (; i < code.size() && code[i] != quote; ++i) {
                if (code[i] == '\\' && i + 1 < code.size()) {
                    const QChar escaped = code[++i];
                    const int digits = escaped == 'u' ? 4 : escaped == 'x' ? 2 : 0;
                    bool hex = false;
                    const ushort unit = code.mid(i + 1, digits).toUShort(&hex, 16);
                    if (digits && hex) {
                        *text += QChar(unit);
                        i += digits;
                    } else {
                        *text += escaped == 'n' ? QChar('\n') : escaped == 't' ? QChar('\t') : escaped;
                    }
                } else {
                    *text += code[i];
                }
            }
            ++i;
        };
        auto skipSpace = [&] {
            while (i < code.size() && code[i].isSpace())
                ++i;
        };
        while (i < code.size()) {
            const QChar c = code[i];
            if (code.mid(i, 2) == "//") {
                i = code.indexOf('\n', i);
                if (i < 0)
                    break;
            } else if (code.mid(i, 2) == "/*") {
                i = code.indexOf("*/", i + 2);
                if (i < 0)
                    break;
                i += 2;
            } else if (c == '"' || c == '\'') {
                QString skipped;
                literal(&skipped);
            } else if (c.isLetter() || c == '_') {
                const qsizetype start = i;
                while (i < code.size() && (code[i].isLetterOrNumber() || code[i] == '_'))
                    ++i;
                const QString word = code.mid(start, i - start);
                skipSpace();
                if ((word != "qsTr" && word != "tr") || i >= code.size() || code[i] != '(')
                    continue;
                ++i;
                skipSpace();
                if (i >= code.size() || (code[i] != '"' && code[i] != '\'')) {
                    *problems << info.fileName() + ": not a literal: " + code.mid(start, 40);
                    continue;
                }
                QString text;
                do {
                    literal(&text);
                    skipSpace();
                } while (i < code.size() && code[i] == '"');
                int depth = 0, commas = 0;
                while (i < code.size()) {
                    const QChar d = code[i];
                    if (d == '"' || d == '\'') {
                        QString skipped;
                        literal(&skipped);
                        continue;
                    }
                    if (d == '(' || d == '[' || d == '{')
                        ++depth;
                    else if ((d == ')' || d == ']' || d == '}') && depth-- == 0)
                        break;
                    else if (d == ',' && depth == 0)
                        ++commas;
                    ++i;
                }
                found[text] = found.value(text) || commas >= 2;
            } else {
                ++i;
            }
        }
    }
    return found;
}

QPair<int, QByteArray> sendHttpJsonSync(QNetworkAccessManager &nam, const QByteArray &verb, const QString &url,
                                        const QByteArray &body = {}, const QString &bearerToken = {},
                                        const QString &sessionId = {}, const QString &protocolVersion = {}) {
    QNetworkRequest req{QUrl(url)};
    if (!body.isEmpty())
        req.setHeader(QNetworkRequest::ContentTypeHeader, QStringLiteral("application/json"));
    if (!bearerToken.isEmpty())
        req.setRawHeader("Authorization", QByteArray("Bearer ") + bearerToken.toUtf8());
    if (!sessionId.isEmpty())
        req.setRawHeader("Mcp-Session-Id", sessionId.toUtf8());
    if (!protocolVersion.isEmpty())
        req.setRawHeader("Mcp-Protocol-Version", protocolVersion.toUtf8());
    req.setTransferTimeout(5000);
    QEventLoop loop;
    QNetworkReply *reply = (verb == "DELETE")
                               ? nam.deleteResource(req)
                               : nam.sendCustomRequest(req, verb, body);
    QObject::connect(reply, &QNetworkReply::finished, &loop, &QEventLoop::quit);
    loop.exec();
    const int status = reply->attribute(QNetworkRequest::HttpStatusCodeAttribute).toInt();
    const QByteArray resp = reply->readAll();
    reply->deleteLater();
    return {status, resp};
}

QPair<int, QByteArray> postJsonSync(QNetworkAccessManager &nam, const QString &url, const QByteArray &body,
                                    const QString &bearerToken = {}, const QString &sessionId = {},
                                    const QString &protocolVersion = {}) {
    return sendHttpJsonSync(nam, "POST", url, body, bearerToken, sessionId, protocolVersion);
}

QPair<int, QByteArray> deleteJsonSync(QNetworkAccessManager &nam, const QString &url,
                                      const QString &bearerToken = {}, const QString &sessionId = {}) {
    return sendHttpJsonSync(nam, "DELETE", url, {}, bearerToken, sessionId);
}

QJsonObject callUnixRpcThreaded(const QString &sockPath, const QString &method, const QJsonObject &params = {}, int timeoutMs = 1500) {
    QJsonObject result;
    QEventLoop loop;
    QThread *worker = QThread::create([&result, sockPath, method, params, timeoutMs] {
        result = OmarchyKit::Core::UnixJsonRpcClient::call(sockPath, method, params, timeoutMs);
    });
    QObject::connect(worker, &QThread::finished, &loop, &QEventLoop::quit);
    worker->start();
    loop.exec();
    worker->wait();
    delete worker;
    return result;
}

} // namespace

class AimvcTests : public QObject {
    Q_OBJECT

private slots:
    void initTestCase() {
        QQuickStyle::setStyle("Basic");
        qmlRegisterType<FractalBackdrop>("OmarchyUI", 1, 0, "FractalBackdrop");
        qmlRegisterType<WavingFlag>("OmarchyUI", 1, 0, "WavingFlag");
    }

    void originResolutionAndSessionParsing() {
        QCOMPARE(Backend::resolveOrigin(""), QString("https://www.musicvideochannel.ai"));
        QCOMPARE(Backend::resolveOrigin("http://evil.example"), QString("https://www.musicvideochannel.ai"));
        QCOMPARE(Backend::resolveOrigin("https://dev.musicvideochannel.ai/"), QString("https://dev.musicvideochannel.ai"));
        QCOMPARE(Backend::resolveOrigin("http://127.0.0.1:8787/"), QString("http://127.0.0.1:8787"));

        const QByteArray okJson = R"({"mode":"hls","channel":{"name":"The AI Music Video Channel"},"streamUrl":"https://dev.musicvideochannel.ai/api/hls/partner/omarchytv/playlist.m3u8?sid=a.b"})";
        const SessionResult ok = Backend::parseSessionResponse(okJson);
        QVERIFY(ok.ok);
        QCOMPARE(ok.mode, QString("hls"));
        QCOMPARE(ok.channelName, QString("The AI Music Video Channel"));

        const QByteArray badJson = R"({"mode":"hls","streamUrl":"http://insecure.example/live.m3u8"})";
        const SessionResult bad = Backend::parseSessionResponse(badJson);
        QVERIFY(!bad.ok);

        // Live AIMVC now-playing & weekly schedule parsers.
        const QByteArray npJson = R"({"isLive":true,"progress":42,"currentSlot":{"id":"slot-1","broadcastTitle":"The First Snow"},"currentItem":{"title":"Neon Horizon","creatorName":"SynthMaker"}})";
        const QVariantMap np = Backend::parseNowPlayingJson(npJson);
        QCOMPARE(np.value("showTitle").toString(), QString("The First Snow"));
        QCOMPARE(np.value("trackTitle").toString(), QString("Neon Horizon"));
        QCOMPARE(np.value("trackCreator").toString(), QString("SynthMaker"));
        QVERIFY(qAbs(np.value("progress").toDouble() - 0.42) < 0.01);

        const QByteArray schedJson = R"({"slots":[{"id":"slot-0","dayOfWeek":1,"startTime":"09:00","endTime":"10:30","durationSeconds":5400,"broadcastTitle":"Morning Beats"},{"id":"slot-1","dayOfWeek":1,"startTime":"21:00","endTime":"22:30","durationSeconds":5400,"broadcastTitle":"The First Snow"}]})";
        const QVariantList sched = Backend::parseWeeklyScheduleJson(schedJson, "slot-1");
        QCOMPARE(sched.size(), 2);
        QCOMPARE(sched[0].toMap().value("title").toString(), QString("The First Snow"));
        QCOMPARE(sched[0].toMap().value("position").toString(), QString("now"));
        QCOMPARE(sched[1].toMap().value("position").toString(), QString("next"));

        // CH 01 partner door /api/omarchy/v1/session must send OmarchyTV/ or AIMVC User-Agent
        // to satisfy musicvideochannel.ai isValidNativeClientUa (prevents 403 invalid_client).
        QTcpServer sessionServer;
        QVERIFY(sessionServer.listen(QHostAddress::LocalHost, 0));
        QString capturedSessionUa;
        QString capturedSessionPath;
        int sessionRequests = 0;
        QObject::connect(&sessionServer, &QTcpServer::newConnection, &sessionServer, [&]() {
            while (QTcpSocket *sock = sessionServer.nextPendingConnection()) {
                auto buf = std::make_shared<QByteArray>();
                QObject::connect(sock, &QTcpSocket::readyRead, sock, [&, sock, buf]() {
                    buf->append(sock->readAll());
                    const int hdrEnd = buf->indexOf("\r\n\r\n");
                    if (hdrEnd < 0)
                        return;
                    const QList<QByteArray> lines = buf->left(hdrEnd).split('\n');
                    const QList<QByteArray> reqParts = lines.value(0).trimmed().split(' ');
                    const QString reqMethod = QString::fromLatin1(reqParts.value(0));
                    const QString reqPath = QString::fromLatin1(reqParts.value(1));
                    QString ua;
                    for (int i = 1; i < lines.size(); ++i) {
                        const QByteArray line = lines.at(i).trimmed();
                        const int colon = line.indexOf(':');
                        if (colon > 0 && line.left(colon).trimmed().toLower() == "user-agent")
                            ua = QString::fromUtf8(line.mid(colon + 1).trimmed());
                    }
                    QByteArray body;
                    QByteArray statusLine = "HTTP/1.1 404 Not Found";
                    if (reqMethod == QStringLiteral("POST") && reqPath == QStringLiteral("/api/omarchy/v1/session")) {
                        ++sessionRequests;
                        capturedSessionPath = reqPath;
                        capturedSessionUa = ua;
                        if (ua.startsWith(QStringLiteral("OmarchyTV/")) || ua.startsWith(QStringLiteral("AIMVC"))) {
                            statusLine = "HTTP/1.1 200 OK";
                            body = QStringLiteral(
                                       "{\"mode\":\"hls\",\"channel\":{\"name\":\"The AI Music Video Channel\"},\"streamUrl\":\"http://127.0.0.1:%1/live.m3u8\"}")
                                       .arg(sessionServer.serverPort())
                                       .toUtf8();
                        } else {
                            statusLine = "HTTP/1.1 403 Forbidden";
                            body = QByteArrayLiteral("{\"error\":\"invalid_client\"}");
                        }
                    }
                    const QByteArray resp = statusLine
                                            + "\r\nContent-Type: application/json\r\nContent-Length: "
                                            + QByteArray::number(body.size()) + "\r\nConnection: close\r\n\r\n" + body;
                    sock->write(resp);
                    sock->disconnectFromHost();
                });
                QObject::connect(sock, &QTcpSocket::disconnected, sock, &QObject::deleteLater);
            }
        });

        QTemporaryDir sessionCfgDir;
        Backend sessionBackend(sessionCfgDir.path());
        sessionBackend.setMvcOrigin(QStringLiteral("http://127.0.0.1:%1").arg(sessionServer.serverPort()));
        QVERIFY(sessionBackend.tuneChannelById(QStringLiteral("mvc-live")));
        QTRY_COMPARE(sessionRequests, 1);
        QCOMPARE(capturedSessionPath, QStringLiteral("/api/omarchy/v1/session"));
        QVERIFY2(capturedSessionUa.startsWith(QStringLiteral("OmarchyTV/"))
                     || capturedSessionUa.startsWith(QStringLiteral("AIMVC")),
                 qPrintable(QStringLiteral("Unexpected CH 01 User-Agent: %1").arg(capturedSessionUa)));
        QTRY_VERIFY(!sessionBackend.activeStreamUrl().isEmpty());
        QVERIFY(sessionBackend.errorText().isEmpty());
    }

    void m3uParserAndChannelModelFiltering() {
        const QString m3u = "#EXTM3U\n"
                            "#EXTINF:-1 group-title=\"Music\" tvg-logo=\"https://cdn.example/1.png\",Channel One\n"
                            "https://stream.example/one.m3u8\n"
                            "#EXTINF:-1,Bad Link\n"
                            "javascript:alert(1)\n"
                            "#EXTINF:-1 tvg-name=\"Fallback Name\",\n"
                            "http://127.0.0.1:8790/test.mp4\n";
        const QList<ChannelEntry> parsed = Backend::parseM3u(m3u);
        QCOMPARE(parsed.size(), 2);
        QCOMPARE(parsed[0].title, QString("Channel One"));
        QCOMPARE(parsed[0].category, QString("Music"));
        QCOMPARE(parsed[0].logoUrl, QString("https://cdn.example/1.png"));
        QCOMPARE(parsed[1].title, QString("Fallback Name"));

        QTemporaryDir dir;
        Backend backend(dir.path());
        QVERIFY(backend.musicVideoChannelEnabled());
        QCOMPARE(backend.channels().size(), 3);
        QCOMPARE(backend.channelModel()->rowCount(), 3);
        QCOMPARE(backend.filteredChannels()->rowCount(), 3);

        backend.filteredChannels()->setCategoryFilter("live");
        QCOMPARE(backend.filteredChannels()->rowCount(), 1);
        backend.filteredChannels()->setCategoryFilter("all");
        backend.filteredChannels()->setSearchQuery("bunny");
        QCOMPARE(backend.filteredChannels()->rowCount(), 1);
        QCOMPARE(backend.filteredChannels()->sourceIndexForRow(0), 1);
        backend.filteredChannels()->setSearchQuery("");

        QVERIFY(!backend.isFavorite("mvc-live"));
        backend.toggleFavorite("mvc-live");
        QVERIFY(backend.isFavorite("mvc-live"));
        backend.filteredChannels()->setCategoryFilter("favorites");
        QCOMPARE(backend.filteredChannels()->rowCount(), 1);

        Backend reloaded(dir.path());
        QVERIFY(reloaded.isFavorite("mvc-live"));
    }

    void connectorParsersAndSmartChannels() {
        const QByteArray ytLines =
            R"({"id":"abc123","title":"Modular Synth Jam","channel":"SynthLab","duration":420,"webpage_url":"https://www.youtube.com/watch?v=abc123"})" "\n"
            R"({"id":"live99","title":"24/7 Chill Stream","uploader":"LoFi","live_status":"is_live"})" "\n";
        const QList<MediaItem> yt = ConnectorManager::parseYtDlpFlatJsonLines(ytLines);
        QCOMPARE(yt.size(), 2);
        QCOMPARE(yt[0].id, QString("yt-abc123"));
        QCOMPARE(yt[0].durationSec, 420);
        QVERIFY(!yt[0].live);
        QVERIFY(yt[1].live);
        QCOMPARE(yt[1].sourceUri, QString("https://www.youtube.com/watch?v=live99"));

        const QByteArray iaSearch = R"({"response":{"docs":[{"identifier":"night_of_the_living_dead","title":"Night of the Living Dead","creator":"George Romero","runtime":"1:36:00"}]}})";
        const QList<MediaItem> ia = ConnectorManager::parseArchiveSearchJson(iaSearch);
        QCOMPARE(ia.size(), 1);
        QCOMPARE(ia[0].id, QString("ia-night_of_the_living_dead"));
        QCOMPARE(ia[0].durationSec, 5760);

        const QByteArray iaMeta = R"({"files":[{"name":"movie_512kb.mp4","format":"512Kb MPEG4","size":"1000000"},{"name":"movie_720p.mp4","format":"h.264","size":"90000000"}]})";
        QCOMPARE(ConnectorManager::pickArchiveMp4FromMetadata("classic1", iaMeta),
                 QString("https://archive.org/download/classic1/movie_720p.mp4"));

        QTemporaryDir mediaDir;
        QVERIFY(write(mediaDir.filePath("Synth_Live_Set.mp4"), "fake"));
        const QList<MediaItem> local = ConnectorManager::scanLocalFolder(mediaDir.path(), "synth");
        QCOMPARE(local.size(), 1);
        QCOMPARE(local[0].connector, QString("local"));

        // Smart channel persistence, filtering, and track skip wrap-around.
        QTemporaryDir cfgDir;
        Backend backend(cfgDir.path());
        backend.connectors()->setLocalMediaDir(mediaDir.path());
        backend.connectors()->setLocalMediaEnabled(true);
        QVERIFY(write(mediaDir.filePath("track1.mp4"), "fake1"));
        QVERIFY(write(mediaDir.filePath("track2.mp4"), "fake2"));
        SmartChannel sc;
        sc.title = QStringLiteral("Late Night Synth");
        sc.query = QStringLiteral("synthwave");
        MediaItem m1;
        m1.id = "local-1";
        m1.connector = "local";
        m1.title = "Track One";
        m1.sourceUri = QUrl::fromLocalFile(mediaDir.filePath("track1.mp4")).toString();
        m1.playableUrl = m1.sourceUri;
        MediaItem m2 = m1;
        m2.id = "local-2";
        m2.title = "Track Two";
        m2.sourceUri = QUrl::fromLocalFile(mediaDir.filePath("track2.mp4")).toString();
        m2.playableUrl = m2.sourceUri;
        sc.items = {m1, m2};

        const QString scId = backend.saveSmartChannel(sc);
        QCOMPARE(backend.smartChannelCount(), 1);
        backend.filteredChannels()->setCategoryFilter("smart");
        QCOMPARE(backend.filteredChannels()->rowCount(), 1);
        backend.filteredChannels()->setCategoryFilter("all");

        QVERIFY(backend.tuneChannelById(scId));
        QVERIFY(backend.currentIsSmart());
        QCOMPARE(backend.currentSmartTrackTitle(), QString("Track One"));
        QCOMPARE(backend.currentSmartTrackPosition(), QString("1/2"));
        backend.handleMediaEnded();
        QCOMPARE(backend.currentSmartTrackTitle(), QString("Track Two"));
        QCOMPARE(backend.currentSmartTrackPosition(), QString("2/2"));

        Backend reloaded(cfgDir.path());
        QCOMPARE(reloaded.smartChannelCount(), 1);
        QVERIFY(reloaded.removeSmartChannel(scId));
        QCOMPARE(reloaded.smartChannelCount(), 0);
    }

    void openStreamConnectorsAndRecursiveInterleaving() {
        // 1. PeerTube / SepiaSearch + HLS picker.
        const QByteArray sepia = R"({"data":[{"uuid":"abc-123","name":"Open Synth Jam","duration":615,"url":"https://tilvids.com/w/abc","channel":{"host":"tilvids.com","name":"synth","displayName":"SynthVerse"},"isLive":false}]})";
        const QList<MediaItem> pt = ConnectorManager::parseSepiaSearchJson(sepia);
        QCOMPARE(pt.size(), 1);
        QCOMPARE(pt[0].connector, QString("peertube"));
        QCOMPARE(pt[0].durationSec, 615);
        QCOMPARE(pt[0].channelRef, QString("https://tilvids.com/api/v1/video-channels/synth/videos"));

        const QByteArray ptVideo = R"({"streamingPlaylists":[{"type":1,"playlistUrl":"https://tilvids.com/static/streaming-playlists/hls/abc-123/master.m3u8"}],"files":[{"resolution":{"id":720},"fileDownloadUrl":"https://tilvids.com/download/abc-720.mp4"}]})";
        QCOMPARE(ConnectorManager::pickPeerTubeStreamUrl(ptVideo),
                 QString("https://tilvids.com/static/streaming-playlists/hls/abc-123/master.m3u8"));

        // 2. NASA Image & Video Library.
        const QByteArray nasa = R"({"collection":{"items":[{"href":"https://images-assets.nasa.gov/video/NHQ_2024/collection.json","data":[{"nasa_id":"NHQ_2024","title":"ISS Spacewalk 4K","center":"JSC"}]}]}})";
        const QList<MediaItem> nasaItems = ConnectorManager::parseNasaSearchJson(nasa);
        QCOMPARE(nasaItems.size(), 1);
        QCOMPARE(nasaItems[0].connector, QString("nasa"));
        QCOMPARE(nasaItems[0].title, QString("ISS Spacewalk 4K"));

        const QByteArray nasaColl = R"(["https://images-assets.nasa.gov/video/NHQ_2024/NHQ_2024~mobile.mp4","https://images-assets.nasa.gov/video/NHQ_2024/NHQ_2024~large.mp4"])";
        QCOMPARE(ConnectorManager::pickNasaMp4FromCollection(nasaColl),
                 QString("https://images-assets.nasa.gov/video/NHQ_2024/NHQ_2024~large.mp4"));

        // 3. media.ccc.de open tech talks.
        const QByteArray ccc = R"({"events":[{"guid":"ccc-38c3-1","title":"Linux Wayland Deep Dive","persons":["Ada Lovelace"],"length":2700,"frontend_link":"https://media.ccc.de/v/38c3-wayland","recordings":[{"mime_type":"video/mp4","recording_url":"https://cdn.media.ccc.de/38c3-wayland-hd.mp4","high_quality":true}]}]})";
        const QList<MediaItem> cccItems = ConnectorManager::parseCccSearchJson(ccc);
        QCOMPARE(cccItems.size(), 1);
        QCOMPARE(cccItems[0].connector, QString("ccc"));
        QCOMPARE(cccItems[0].playableUrl, QString("https://cdn.media.ccc.de/38c3-wayland-hd.mp4"));

        // 4. iptv-org legal live TV index join + NSFW guard.
        const QByteArray iptvCh = R"([{"id":"nasa.us","name":"NASA TV Public","country":"US","categories":["science"],"is_nsfw":false},{"id":"bad.xx","name":"Adult TV","country":"US","categories":["xxx"],"is_nsfw":true}])";
        const QByteArray iptvSt = R"([{"channel":"nasa.us","url":"https://ntv1.akamaized.net/hls/live/2014075/NASA-NTV1-HLS/master.m3u8"},{"channel":"bad.xx","url":"https://evil.example/nsfw.m3u8"}])";
        const QList<MediaItem> iptvItems = ConnectorManager::searchIptvOrgJson(iptvCh, iptvSt, "nasa science", 5);
        QCOMPARE(iptvItems.size(), 1);
        QCOMPARE(iptvItems[0].connector, QString("iptv_org"));
        QVERIFY(iptvItems[0].live);

        // 5. YouTube Atom RSS XML parser.
        const QByteArray atomXml = R"(<?xml version="1.0" encoding="UTF-8"?><feed xmlns:yt="http://www.youtube.com/xml/schemas/2015"><title>SynthLab</title><entry><yt:videoId>xyz789</yt:videoId><title>Analog Tape Loops</title><author><name>SynthLab</name></author></entry></feed>)";
        const QList<MediaItem> atomItems = ConnectorManager::parseYoutubeAtomFeed(atomXml);
        QCOMPARE(atomItems.size(), 1);
        QCOMPARE(atomItems[0].id, QString("yt-xyz789"));
        QCOMPARE(atomItems[0].sourceUri, QString("https://www.youtube.com/watch?v=xyz789"));

        // 6. Deduplication (tracking query params stripped) & round-robin interleaving.
        MediaItem dup = atomItems[0];
        dup.sourceUri = QStringLiteral("https://www.youtube.com/watch?v=xyz789&utm_source=share");
        const QList<MediaItem> interleaved =
            ConnectorManager::deduplicateAndInterleave({{atomItems[0], dup}, pt, cccItems});
        QCOMPARE(interleaved.size(), 3);
        QCOMPARE(interleaved[0].connector, QString("youtube"));
        QCOMPARE(interleaved[1].connector, QString("peertube"));
        QCOMPARE(interleaved[2].connector, QString("ccc"));

        // 7. Regression: expandFromSeedsAsync fallback (no YT/PT/IA seed edges) invokes callback cleanly.
        ConnectorManager mgr;
        mgr.setYoutubeEnabled(false);
        mgr.setPeertubeEnabled(false);
        mgr.setArchiveEnabled(false);
        mgr.setNasaEnabled(false);
        mgr.setCccEnabled(false);
        mgr.setIptvOrgEnabled(false);
        mgr.setLocalMediaEnabled(false);
        bool expandCalled = false;
        mgr.expandFromSeedsAsync(cccItems, QStringLiteral("linux"), 4,
                                 [&expandCalled](const QList<MediaItem> &, const QString &) {
                                     expandCalled = true;
                                 });
        QVERIFY(expandCalled);

        // 8. SSRF hardening: reject IPv4-mapped IPv6, IPv6 ULA, metadata IPs, and private probes.
        QVERIFY(ConnectorManager::isSafePublicHttpsUrl(QUrl(QStringLiteral("https://omarchyrocks.com/api/stream"))));
        QVERIFY(ConnectorManager::isSafePublicHttpsUrl(QUrl(QStringLiteral("https://8.8.8.8/test"))));
        QVERIFY(!ConnectorManager::isSafePublicHttpsUrl(QUrl(QStringLiteral("https://[::ffff:127.0.0.1]/secret"))));
        QVERIFY(!ConnectorManager::isSafePublicHttpsUrl(QUrl(QStringLiteral("https://[::ffff:169.254.169.254]/latest"))));
        QVERIFY(!ConnectorManager::isSafePublicHttpsUrl(QUrl(QStringLiteral("https://[fd00::1]/internal"))));
        QVERIFY(!ConnectorManager::isSafePublicHttpsUrl(QUrl(QStringLiteral("https://169.254.169.254/latest"))));
        QVERIFY(!ConnectorManager::isSafeLocalMediaUrl(QStringLiteral("file:///etc/passwd"), QString(), true));

        bool probeCalled = false;
        bool probeOk = true;
        mgr.probeStreamAsync(QStringLiteral("http://127.0.0.1:47719/mcp"),
                             [&](bool ok, int, const QString &) {
                                 probeCalled = true;
                                 probeOk = ok;
                             });
        QVERIFY(probeCalled);
        QVERIFY(!probeOk);

        bool probeV6Called = false;
        bool probeV6Ok = true;
        mgr.probeStreamAsync(QStringLiteral("https://[::ffff:169.254.169.254]/latest"),
                             [&](bool ok, int, const QString &) {
                                 probeV6Called = true;
                                 probeV6Ok = ok;
                             });
        QVERIFY(probeV6Called);
        QVERIFY(!probeV6Ok);
    }

    void playlistStudioCodecSharingAndUndo() {
        SmartChannel ch;
        ch.title = QStringLiteral("Space & Synth Night");
        ch.folder = QStringLiteral("Late Night");
        ch.playMode = QStringLiteral("shuffle");
        ch.query = QStringLiteral("nasa synth");
        ch.tags = {QStringLiteral("space"), QStringLiteral("synth")};

        MediaItem a;
        a.id = QStringLiteral("nasa-1");
        a.connector = QStringLiteral("nasa");
        a.title = QStringLiteral("Earth From Orbit");
        a.creator = QStringLiteral("NASA JSC");
        a.durationSec = 300;
        a.sourceUri = QStringLiteral("https://images-assets.nasa.gov/video/1/collection.json");
        a.playableUrl = QStringLiteral("https://images-assets.nasa.gov/video/1/earth~large.mp4");

        MediaItem b;
        b.id = QStringLiteral("ccc-1");
        b.connector = QStringLiteral("ccc");
        b.title = QStringLiteral("Wayland Compositors");
        b.creator = QStringLiteral("CCC");
        b.durationSec = 1800;
        b.sourceUri = QStringLiteral("https://media.ccc.de/v/wayland");
        b.playableUrl = QStringLiteral("https://cdn.media.ccc.de/wayland.mp4");

        ch.items = {a, b};

        // 1. Serverless aimvc:// share URI round-trip + domain inspection (legacy omarchytv:// also supported).
        const QString uri = PlaylistCodec::encodeShareUri(ch);
        QVERIFY(uri.startsWith(QStringLiteral("aimvc://playlist?v=1&d=")));
        const PlaylistDecodeResult uriDec = PlaylistCodec::decodeShareUri(uri);
        QVERIFY2(uriDec.ok, qPrintable(uriDec.error));
        // Both aimvc:// and legacy omarchytv:// share URI schemes decode identically.
        QString legacyUri = uri;
        legacyUri.replace(QStringLiteral("aimvc://"), QStringLiteral("omarchytv://"));
        QVERIFY(PlaylistCodec::decodeShareUri(legacyUri).ok);
        QCOMPARE(uriDec.channel.title, ch.title);
        QCOMPARE(uriDec.channel.folder, ch.folder);
        QCOMPARE(uriDec.channel.playMode, QString("shuffle"));
        QCOMPARE(uriDec.channel.items.size(), 2);
        QVERIFY(uriDec.domains.contains(QStringLiteral("images-assets.nasa.gov")));
        QVERIFY(uriDec.domains.contains(QStringLiteral("cdn.media.ccc.de")));

        // Security: reject forged zip-bomb header & file:// / javascript: payloads.
        QByteArray fakeBomb(10, '\x00');
        fakeBomb[0] = '\x7f'; // ~2 GiB uncompressed header
        const QString bombUri = QStringLiteral("omarchytv://playlist?v=1&d=")
                                + QString::fromLatin1(fakeBomb.toBase64(QByteArray::Base64UrlEncoding));
        QVERIFY(!PlaylistCodec::decodeShareUri(bombUri).ok);

        const QByteArray evilJson = R"JSON({"v":1,"t":"Evil","i":[{"c":"local","t":"Passwd","u":"file:///etc/passwd"},{"c":"iptv","t":"XSS","u":"javascript:alert(1)"}]})JSON";
        const QString evilUri = QStringLiteral("omarchytv://playlist?v=1&d=")
                                + QString::fromLatin1(qCompress(evilJson, 9).toBase64(QByteArray::Base64UrlEncoding));
        QVERIFY(!PlaylistCodec::decodeShareUri(evilUri).ok);

        // 2. Lossless JSON bundle round-trip.
        const QByteArray bundle = PlaylistCodec::toBundleJson(ch);
        const PlaylistDecodeResult jsonDec = PlaylistCodec::fromBundleJson(bundle);
        QVERIFY(jsonDec.ok);
        QCOMPARE(jsonDec.channel.items.size(), 2);
        QCOMPARE(jsonDec.channel.folder, QString("Late Night"));

        // 3. Extended M3U8 export & import round-trip.
        const QString m3u8 = PlaylistCodec::toExtendedM3u8(ch);
        QVERIFY(m3u8.contains(QStringLiteral("#PLAYLIST:Space & Synth Night")));
        QVERIFY(m3u8.contains(QStringLiteral("#EXT-OMARCHY-CONNECTOR:nasa")));
        const PlaylistDecodeResult m3uDec = PlaylistCodec::fromExtendedM3u8(m3u8);
        QVERIFY(m3uDec.ok);
        QCOMPARE(m3uDec.channel.title, ch.title);
        QCOMPARE(m3uDec.channel.items.size(), 2);
        QCOMPARE(m3uDec.channel.items[0].connector, QString("nasa"));

        // 4. PlaylistItemsModel drag reorder (up + down), dedupe, remove.
        PlaylistItemsModel model;
        model.setItems({a, b, a});
        QCOMPARE(model.count(), 3);
        QCOMPARE(model.deduplicate(), 1);
        QCOMPARE(model.count(), 2);
        QVERIFY(model.moveItem(0, 1));
        QCOMPARE(model.items()[0].id, b.id);
        QVERIFY(model.moveItem(1, 0));
        QCOMPARE(model.items()[0].id, a.id);
        QVERIFY(model.removeItem(1));
        QCOMPARE(model.count(), 1);

        // 5. Backend merge, reorder, editor, Safe Import Preview, & Ctrl+Z Undo!
        QTemporaryDir cfgDir;
        Backend backend(cfgDir.path());
        const QString id1 = backend.saveSmartChannel(ch);

        SmartChannel ch2;
        ch2.title = QStringLiteral("Extra Talks");
        MediaItem c = b;
        c.id = QStringLiteral("ccc-2");
        c.title = QStringLiteral("Kernel Talk");
        c.sourceUri = QStringLiteral("https://media.ccc.de/v/kernel");
        c.playableUrl = QStringLiteral("https://cdn.media.ccc.de/kernel.mp4");
        ch2.items = {b, c}; // b is duplicate with ch, c is new
        const QString id2 = backend.saveSmartChannel(ch2);

        QCOMPARE(backend.smartChannelCount(), 2);
        QVERIFY(backend.reorderSmartChannels(id1, id2));
        QVERIFY(backend.canUndoPlaylist());

        QVERIFY(backend.mergePlaylists(id2, id1, false));
        const SmartChannel *merged = backend.findSmartChannel(id1);
        QVERIFY(merged);
        QCOMPARE(merged->items.size(), 3); // a, b, c (deduplicated!)

        // Undo merge restores exact 2-item state!
        QVERIFY(backend.undoLastPlaylistChange());
        merged = backend.findSmartChannel(id1);
        QVERIFY(merged);
        QCOMPARE(merged->items.size(), 2);

        // Safe Import Preview never silently saves until confirmPendingImport!
        QSignalSpy previewSpy(&backend, &Backend::importPreviewReady);
        QVERIFY(backend.previewImportFromString(uri));
        QCOMPARE(previewSpy.count(), 1);
        QCOMPARE(backend.smartChannelCount(), 2);
        const QString importedId = backend.confirmPendingImport(false);
        QVERIFY(!importedId.isEmpty());
        QCOMPARE(backend.smartChannelCount(), 3);

        // Editor move + remove persistence.
        QVERIFY(backend.openPlaylistEditor(id1));
        QCOMPARE(backend.editorModel()->count(), 2);
        backend.editorMoveItem(0, 1);
        QCOMPARE(backend.findSmartChannel(id1)->items[0].id, b.id);
        backend.editorRemoveItem(0);
        QCOMPARE(backend.findSmartChannel(id1)->items.size(), 1);
        backend.closePlaylistEditor();
    }

    void bezzConsentRequiresPrivateCompleteRecordAndCurrentScope() {
        QTemporaryDir root;
        Backend backend(root.filePath("cfg"));
        ConsentStore store(backend.configDir());
        const auto deny = [&] {
            const auto record = store.read();
            QVERIFY(!record.isGranted());
            QCOMPARE(record.defaultMode, QStringLiteral("observe"));
            QVERIFY(!record.scopeOsAgentAcp && !record.scopeExternalMcpRegister);
            QVERIFY(!record.scopeLiveTelemetrySpotlight && !record.scopeSafeLocalWrites);
        };
        deny();
        // Use Kit's production writer independently of the Rocks adapter.
        OmarchyKit::AgentMesh::ConsentStore kit(backend.configDir(), QStringLiteral("omarchy-rocks"));
        kit.grant("codrive", true, false, true, false, "agy", false, "gemini-pro");
        const auto saved = OmarchyKit::Core::FsUtil::readOwnedFileStrict(store.filePath(), true);
        QVERIFY(saved.has_value());
        QVERIFY(store.read().isGranted());
        const QJsonObject original = QJsonDocument::fromJson(*saved).object();
        for (const char *key : {"version", "decision", "defaultMode", "scopes", "updatedAt",
                                "preferredHarness", "preferredModel", "mcpRegistered", "mcpServerName"}) {
            QJsonObject modified = original;
            modified.remove(key);
            QVERIFY(write(store.filePath(), QJsonDocument(modified).toJson()));
            deny();
        }
        const auto originalScopes = original.value("scopes").toObject();
        QJsonObject emptyScopes;
        for (const QString &key : originalScopes.keys()) {
            QJsonObject changed = original;
            auto partial = originalScopes;
            partial.remove(key);
            changed["scopes"] = partial;
            QVERIFY(write(store.filePath(), QJsonDocument(changed).toJson()));
            deny();
            emptyScopes[key] = false;
        }
        auto modified = original;
        modified["scopes"] = emptyScopes;
        QVERIFY(write(store.filePath(), QJsonDocument(modified).toJson()));
        deny();
        modified = original;
        modified["updatedAt"] = "invalid-date";
        QVERIFY(write(store.filePath(), QJsonDocument(modified).toJson()));
        deny();
        QVERIFY(!store.grant("invalid", true, false, false, false).isGranted());
        deny();
        QVERIFY(!store.grant("codrive", false, false, false, false).isGranted());
        deny();
        auto invalid = ConsentStore::pending();
        invalid.decision = QStringLiteral("granted");
        QVERIFY(!store.tryWrite(invalid));
        invalid.scopeOsAgentAcp = true;
        invalid.defaultMode = QStringLiteral("invalid");
        QVERIFY(!store.tryWrite(invalid));
        deny();
        modified["updatedAt"] = 12345;
        QVERIFY(write(store.filePath(), QJsonDocument(modified).toJson()));
        deny();
        modified = original;
        auto scopes = modified.value("scopes").toObject();
        scopes["safe_local_writes"] = "false";
        modified["scopes"] = scopes;
        QVERIFY(write(store.filePath(), QJsonDocument(modified).toJson()));
        deny();
        modified = original;
        modified["version"] = 2;
        QVERIFY(write(store.filePath(), QJsonDocument(modified).toJson()));
        deny();
        modified = original;
        modified["decision"] = "revoked";
        QVERIFY(write(store.filePath(), QJsonDocument(modified).toJson()));
        deny();
        QVERIFY(write(store.filePath(), *saved));
        QVERIFY(QFile::setPermissions(store.filePath(), QFile::ReadOwner | QFile::WriteOwner | QFile::ReadGroup));
        deny();
        QVERIFY(QFile::setPermissions(store.filePath(), QFile::ReadOwner | QFile::WriteOwner));
        BezzController bezz(&backend, root.filePath("state"), root.filePath("data"), true, false);
        QVERIFY(bezz.consentGranted());
        QCOMPARE(bezz.drivingMode(), QStringLiteral("codrive"));
        QCOMPARE(bezz.preferredHarness(), QStringLiteral("agy"));
        QCOMPARE(bezz.activeModelId(), QStringLiteral("gemini-pro"));
        QVERIFY(!bezz.acpConnected());
        bezz.refreshHost();
        QVERIFY(!bezz.acpConnected());
        bezz.ensureAgentReady();
        QVERIFY(bezz.acpConnected());
        QVERIFY(bezz.invokeMcpTool("bezz_get_state", {}).contains("watchHistory"));
        kit.revoke();
        QVERIFY(!bezz.invokeMcpTool("bezz_get_state", {}).contains("watchHistory"));
        bezz.ensureAgentReady();
        QVERIFY(!bezz.acpConnected());
        QVERIFY(!bezz.consentGranted());
        QCOMPARE(bezz.drivingMode(), QStringLiteral("observe"));
        bezz.setPreferredHarness("agy");
        QCOMPARE(store.read().decision, QStringLiteral("revoked"));
        bezz.grantOsAgent("observe", true, false, false, false, "agy");
        QVERIFY(bezz.acpConnected());
        const auto state = bezz.invokeMcpTool("bezz_get_state", {});
        QVERIFY(!state.contains("watchHistory") && !state.contains("currentTitle") && !state.contains("liveShowTitle"));
        const auto channels = bezz.invokeMcpTool("bezz_list_channels", {});
        QVERIFY(channels.value("ok").toBool() && !channels.contains("networkStats"));
        for (const auto &channel : channels.value("channels").toArray())
            QVERIFY(!channel.toObject().contains("liveShowTitle"));
        bezz.grantOsAgent("codrive", false, false, false, false, "agy");
        QVERIFY(!bezz.acpConnected());
        QCOMPARE(store.read().decision, QStringLiteral("local_only"));
        bezz.ensureAgentReady();
        QVERIFY(!bezz.osAgentActive());
        // An unwritable target cannot grant permissions in memory.
        QVERIFY(QFile::remove(store.filePath()));
        QVERIFY(QDir().mkdir(store.filePath()));
        bezz.grantOsAgent("codrive", true, true, true, true, "agy");
        QVERIFY(!bezz.consentGranted());
        QVERIFY(!bezz.acpConnected());
        deny();
    }

    void bezzDeferredImportRequiresSameConsent() {
        QTemporaryDir root;
        QTcpServer hub;
        QVERIFY(hub.listen(QHostAddress::LocalHost, 0));
        Backend backend(root.filePath("cfg"));
        backend.playlistHub()->setHubUrl(QStringLiteral("http://127.0.0.1:%1").arg(hub.serverPort()));
        QVERIFY(backend.playlistHub()->hubUrl().startsWith("http://127.0.0.1:"));
        BezzController bezz(&backend, root.filePath("st"), root.filePath("dt"), true, false);
        bezz.setPrivacyLockDir(root.filePath("locks"));
        OmarchyKit::AgentMesh::PrivacyShieldLock shield(root.filePath("locks"));
        const QByteArray body = R"({"ok":true,"playlist":{"id":"fixture","title":"Fixture","items":[{"title":"Test","sourceUri":"https://www.youtube.com/watch?v=fixture1234"}]}})";
        const int before = backend.smartChannelCount();
        enum Change { Revoke, Replace, Shield, None };
        for (Change change : {Revoke, Replace, Shield, None}) {
            bezz.grantOsAgent("codrive", false, false, false, true);
            QJsonObject result;
            bezz.invokeMcpToolAsync("bezz_import_community_playlist", {{"playlistId", "fixture"}},
                                    [&](const QJsonObject &reply) { result = reply; });
            QTRY_VERIFY(hub.hasPendingConnections());
            auto *peer = hub.nextPendingConnection();
            QTRY_VERIFY(peer->bytesAvailable() > 0);
            peer->readAll();
            if (change == Revoke)
                bezz.revokeOsAgent();
            if (change == Replace)
                bezz.grantOsAgent("codrive", false, false, false, true);
            if (change == Shield)
                QVERIFY(shield.acquire("deferred-import", "consent-test"));
            peer->write("HTTP/1.1 200 OK\r\nConnection: close\r\nContent-Type: application/json\r\nContent-Length: "
                        + QByteArray::number(body.size()) + "\r\n\r\n" + body);
            peer->disconnectFromHost();
            QTRY_VERIFY(!result.isEmpty());
            QCOMPARE(result.value("ok").toBool(), change == None);
            QCOMPARE(backend.smartChannelCount(), before + (change == None ? 1 : 0));
            if (change == Shield)
                shield.release();
        }
        const QJsonObject channel{{"channelId", "smart-fixture"}};
        const auto playlist = bezz.invokeMcpTool("bezz_get_playlist", channel);
        QVERIFY(playlist.value("ok").toBool());
        QVERIFY(!playlist.contains("cursor"));
        QVERIFY(bezz.invokeMcpTool("bezz_list_channels", {}).value("savedCursorsMatch").toBool());
        bezz.grantOsAgent("observe", false, false, true, false);
        QVERIFY(bezz.invokeMcpTool("bezz_get_playlist", channel).contains("cursor"));
    }

    void bezzConsentSheetOptInAndReconnect() {
        QTemporaryDir root;
        Backend backend(root.filePath("cfg"));
        ConsentStore store(backend.configDir());
        BezzController bezz(&backend, root.filePath("st"), root.filePath("dt"), true, false);
        Theme theme;
        SkinManager skin(root.filePath("skins"));
        QQmlApplicationEngine engine;
        engine.addImportPath(QStringLiteral("qrc:/"));
        engine.addImportPath(QStringLiteral("qrc:/qt/qml"));
        engine.rootContext()->setContextProperty("backend", &backend);
        engine.rootContext()->setContextProperty("bezz", &bezz);
        engine.rootContext()->setContextProperty("theme", &theme);
        engine.rootContext()->setContextProperty("skin", &skin);
        engine.loadData("import QtQuick\nimport 'qrc:/views' as Views\n"
                        "Window { visible: true; width: 460; height: 860; Views.BezzConsentSheet { objectName: 'sheet' } }");
        QVERIFY(!engine.rootObjects().isEmpty());
        auto *win = qobject_cast<QQuickWindow *>(engine.rootObjects().first());
        QVERIFY(win && QTest::qWaitForWindowExposed(win));
        auto *sheet = win->findChild<QObject *>("sheet");
        QVERIFY(sheet);
        const auto open = [&] {
            QVERIFY(QMetaObject::invokeMethod(sheet, "openOnTab", Q_ARG(QVariant, QStringLiteral("permissions"))));
            QTRY_VERIFY(sheet->property("opened").toBool());
        };
        const auto press = [&](const QString &name) {
            auto *control = item(win->contentItem(), name);
            QVERIFY2(control && control->isEnabled(), qPrintable(name));
            control->forceActiveFocus();
            QTest::keyClick(win, Qt::Key_Space);
        };
        open();
        auto *grant = item(win->contentItem(), "bezzGrant");
        QVERIFY(grant);
        const auto checkLocal = [&] {
            QCOMPARE(sheet->property("selectedMode").toString(), QStringLiteral("observe"));
            for (const char *scope : {"scopeAcp", "scopeMcp", "scopeTelemetry", "scopeSafeWrites"})
                QVERIFY2(!sheet->property(scope).toBool(), scope);
            QVERIFY(!grant->isEnabled());
            QVERIFY(!bezz.consentGranted() && !bezz.acpConnected());
        };
        checkLocal();
        press("bezzAllowTelemetry");
        QVERIFY(sheet->property("scopeTelemetry").toBool());
        QTest::keyClick(win, Qt::Key_Escape);
        QTRY_VERIFY(!sheet->property("visible").toBool());
        QVERIFY(!QFile::exists(store.filePath()));
        open();
        checkLocal();
        press("bezzLocalOnly");
        QTRY_VERIFY(!sheet->property("visible").toBool());
        QCOMPARE(store.read().decision, QStringLiteral("local_only"));
        open();
        checkLocal();
        press("bezzAllowAcp");
        press("bezzMode-codrive");
        QVERIFY(grant->isEnabled());
        press("bezzGrant");
        QTRY_VERIFY(!sheet->property("visible").toBool());
        QVERIFY(store.read().scopeOsAgentAcp);
        open();
        QCOMPARE(sheet->property("selectedMode").toString(), QStringLiteral("codrive"));
        QVERIFY(sheet->property("scopeAcp").toBool());
        QVERIFY(!sheet->property("scopeMcp").toBool());
        QVERIFY(!sheet->property("scopeTelemetry").toBool());
        QVERIFY(!sheet->property("scopeSafeWrites").toBool());
        press("bezzRevoke");
        QTRY_VERIFY(!sheet->property("visible").toBool());
        QCOMPARE(store.read().decision, QStringLiteral("revoked"));
        open();
        checkLocal();
        bezz.ensureAgentReady();
        QVERIFY(!bezz.osAgentActive());
    }

    void bezzConsentAcpSecurityAndMcpLoopback() {
        // ACP permission gate strictly inspects structured tool names — even adversarial
        // shell/file calls whose arguments mention `aimvc` or `bezz_` MUST be rejected!
        QVERIFY(AcpClient::isPermittedToolCall(QJsonObject{{"name", "bezz_search_sources"}}));
        QVERIFY(AcpClient::isPermittedToolCall(QJsonObject{{"name", "mcp__omarchy-rocks__bezz_get_state"}}));
        QVERIFY(AcpClient::isPermittedToolCall(QJsonObject{{"name", "mcp__aimvc__bezz_get_state"}}));
        QVERIFY(AcpClient::isPermittedToolCall(QJsonObject{
            {"name", "call_mcp_tool"},
            {"arguments", QJsonObject{{"ServerName", "omarchy-rocks"}, {"ToolName", "bezz_get_state"}}},
        }));
        QVERIFY(AcpClient::isPermittedToolCall(QJsonObject{
            {"name", "call_mcp_tool"},
            {"arguments", QJsonObject{{"ServerName", "aimvc"}, {"ToolName", "bezz_get_state"}}},
        }));
        // Real `agy acp` wire shape uses `"args"` instead of `"arguments"`.
        QVERIFY(AcpClient::isPermittedToolCall(QJsonObject{
            {"name", "call_mcp_tool"},
            {"args", QJsonObject{{"ServerName", "aimvc"}, {"ToolName", "bezz_search_sources"}}},
        }));
        const QString validAgySchema =
            QDir::homePath() + QStringLiteral("/.gemini/antigravity-cli/mcp/aimvc/bezz_get_state.json");
        const QString validCfgSchema =
            QStandardPaths::writableLocation(QStandardPaths::ConfigLocation)
            + QStringLiteral("/mcp/aimvc/bezz_get_state.json");
        QVERIFY(AcpClient::isPermittedToolCall(QJsonObject{
            {"name", "read_file"},
            {"args", QJsonObject{{"Path", validAgySchema}}},
        }));
        QVERIFY(AcpClient::isPermittedToolCall(QJsonObject{
            {"name", "read_file"},
            {"path", validCfgSchema},
        }));
        QVERIFY(!AcpClient::isPermittedToolCall(QJsonObject{
            {"name", "call_mcp_tool"},
            {"args", QJsonObject{{"ServerName", "other-server"}, {"ToolName", "bezz_get_state"}}},
        }));
        // Unanchored `/mcp/<server>/` and `/tmp/mcp/<server>/` paths MUST be rejected (P2-6 regression).
        QVERIFY(!AcpClient::isPermittedToolCall(QJsonObject{{"name", "read_file"}, {"path", "/tmp/mcp/aimvc/x.json"}}));
        QVERIFY(!AcpClient::isPermittedToolCall(QJsonObject{{"name", "read_file"}, {"path", "/mcp/aimvc/bezz_get_state.json"}}));
        QVERIFY(!AcpClient::isPermittedToolCall(QJsonObject{{"name", "read_file"}, {"path", "/mcp/aimvc/../../etc/passwd"}}));
        QVERIFY(!AcpClient::isPermittedToolCall(QJsonObject{{"name", "read_file"}, {"path", validAgySchema + "/../../etc/passwd"}}));
        QVERIFY(!AcpClient::isPermittedToolCall(QJsonObject{{"name", "run_command"}, {"command", "echo aimvc bezz_ && rm -rf /"}}));
        QVERIFY(!AcpClient::isPermittedToolCall(QJsonObject{{"name", "bash"}, {"command", "aimvc"}}));
        QVERIFY(!AcpClient::isPermittedToolCall(QJsonObject{{"name", "write_file"}, {"path", "/tmp/aimvc-evil"}}));
        QVERIFY(!AcpClient::isPermittedToolCall(QJsonObject{
            {"name", "call_mcp_tool"},
            {"arguments", QJsonObject{{"ServerName", "other-server"}, {"ToolName", "bezz_get_state"}}},
        }));

        // Constant-time comparison & loopback Host validation (anti DNS-rebinding).
        QVERIFY(omarchy::fs::constantTimeEquals("secret123", "secret123"));
        QVERIFY(!omarchy::fs::constantTimeEquals("secret123", "secret124"));
        QVERIFY(!omarchy::fs::constantTimeEquals("short", "longer"));
        QVERIFY(McpLoopbackServer::isLoopbackHostHeader("127.0.0.1:41257", 41257));
        QVERIFY(McpLoopbackServer::isLoopbackHostHeader("localhost:41257", 41257));
        QVERIFY(!McpLoopbackServer::isLoopbackHostHeader("evil.example:41257", 41257));
        QVERIFY(!McpLoopbackServer::isLoopbackHostHeader("", 41257));

        // ConsentStore 0600 grant -> local_only -> revoke lifecycle.
        QTemporaryDir dir;
        ConsentStore store(dir.path());
        QCOMPARE(store.read().decision, QString("pending"));
        const auto granted = store.grant("codrive", true, true, true, true, "agy", true);
        QVERIFY(granted.isGranted());
        QVERIFY(store.read().scopeOsAgentAcp);
        QCOMPARE(store.setLocalOnly().decision, QString("local_only"));
        QCOMPARE(store.revoke().decision, QString("revoked"));

        // Host probe mock mode & smart channel title derivation.
        const auto host = OmarchyHostProbe::probe(AppIdentity{}, true);
        QVERIFY(host.isOmarchy);
        QCOMPARE(host.defaultAgent, QString("agy"));
        QCOMPARE(BezzController::deriveSmartChannelTitle("Build me a synthwave visual channel"),
                 QString("Synthwave Visual"));

        // Live OS default agent watcher (~/.config/omarchy/defaults/agent).
        QTemporaryDir defaultsDir;
        QVERIFY(write(defaultsDir.filePath("agent"), "agy\n"));
        OmarchyAgentWatcher watcher(defaultsDir.path());
        QCOMPARE(watcher.defaultAgent(), QString("agy"));
        QVERIFY(write(defaultsDir.filePath("agent"), "claude\n"));
        QTRY_COMPARE(watcher.defaultAgent(), QString("claude"));

        // Headless CLI transport command-builder for non-ACP harnesses (with `--` safety).
        const auto claudeSpec = HeadlessCliClient::buildCommandSpec("claude", "sonnet", "/tmp/m.json", "sys", "--weird");
        QVERIFY(claudeSpec.valid);
        QCOMPARE(claudeSpec.program, QString("claude"));
        QVERIFY(claudeSpec.args.contains("--mcp-config"));
        QCOMPARE(claudeSpec.args.at(claudeSpec.args.size() - 2), QString("--"));
        QCOMPARE(claudeSpec.args.last(), QString("--weird"));

        const auto piSpec = HeadlessCliClient::buildCommandSpec("pi", "", "", "sys", "hello");
        QVERIFY(piSpec.valid);
        QCOMPARE(piSpec.program, QString("pi"));
        QVERIFY(piSpec.args.contains("-p"));

        const auto codexSpec = HeadlessCliClient::buildCommandSpec("codex", "o4", "", "sys", "hello");
        QVERIFY(codexSpec.valid);
        QCOMPARE(codexSpec.program, QString("codex"));
        QVERIFY(codexSpec.args.contains("exec"));

        struct ScopedLoopbackEnv {
            ~ScopedLoopbackEnv() {
                qunsetenv("OMARCHY_ROCKS_ENABLE_LOOPBACK_TCP");
                qunsetenv("AIMVC_ENABLE_LOOPBACK_TCP");
            }
        } loopbackEnvGuard;
        qunsetenv("OMARCHY_ROCKS_ENABLE_LOOPBACK_TCP");
        qunsetenv("AIMVC_ENABLE_LOOPBACK_TCP");

        // Security default: 127.0.0.1 loopback TCP listener MUST be disabled unless explicitly opted in,
        // while AF_UNIX {acp,mcp,control}.sock daemon transport starts cleanly!
        {
            QTemporaryDir cfgNoTcp, stateNoTcp, dataNoTcp;
            Backend backendNoTcp(cfgNoTcp.path());
            BezzController bezzNoTcp(&backendNoTcp, stateNoTcp.path(), dataNoTcp.path(), true, true, defaultsDir.path());
            QVERIFY(!bezzNoTcp.mcpRunning());
            QVERIFY(!bezzNoTcp.loopbackTcpEnabled());
            QVERIFY(bezzNoTcp.daemonRunning());
            QVERIFY(QFileInfo::exists(bezzNoTcp.acpSocketPath()));
            QVERIFY(QFileInfo::exists(bezzNoTcp.mcpSocketPath()));
            QVERIFY(QFileInfo::exists(bezzNoTcp.controlSocketPath()));
        }

        // Explicit opt-in enables real async loopback MCP HTTP JSON-RPC server + Bearer auth + CSRF Origin check.
        qputenv("OMARCHY_ROCKS_ENABLE_LOOPBACK_TCP", "1");
        QTemporaryDir cfgDir, stateDir, dataDir;
        Backend backend(cfgDir.path());
        BezzController bezz(&backend, stateDir.path(), dataDir.path(), true, true, defaultsDir.path());
        QVERIFY(bezz.loopbackTcpEnabled());
        QVERIFY(bezz.mcpRunning());
        QVERIFY(!bezz.mcpOrigin().isEmpty());

        // Multi-harness & model selection persistence.
        QCOMPARE(bezz.preferredHarness(), QString("auto"));
        QVERIFY(bezz.availableHarnesses().size() >= 3);
        bezz.grantOsAgent("codrive", true, false, true, true, "agy", "gemini-pro");
        QVERIFY(bezz.acpConnected());
        QCOMPARE(bezz.effectiveHarness(), QString("agy"));
        QCOMPARE(bezz.activeModelId(), QString("gemini-pro"));
        QVERIFY(bezz.availableModels().size() >= 2);
        bezz.setPreferredModel("gemini-flash");
        QCOMPARE(bezz.activeModelId(), QString("gemini-flash"));
        bezz.setPreferredHarness("pi");
        QCOMPARE(bezz.effectiveHarness(), QString("pi"));
        QVERIFY(bezz.osAgentActive());
        bezz.setPreferredHarness("curator");
        QCOMPARE(bezz.effectiveHarness(), QString("curator"));
        QVERIFY(!bezz.osAgentActive());
        bezz.setPreferredHarness("auto");

        // Connector toggle persistence across restarts.
        QVERIFY(bezz.youtubeEnabled());
        bezz.setYoutubeEnabled(false);
        bezz.setLocalMediaEnabled(true);
        {
            Backend reloadedCfg(cfgDir.path());
            QVERIFY(!reloadedCfg.connectors()->youtubeEnabled());
            QVERIFY(reloadedCfg.connectors()->localMediaEnabled());
        }
        bezz.setYoutubeEnabled(true);
        bezz.setLocalMediaEnabled(false);

        QFile tokFile(dataDir.filePath("agent-os-token"));
        QVERIFY(tokFile.open(QIODevice::ReadOnly));
        const QString token = QString::fromUtf8(tokFile.readAll()).trimmed();
        QVERIFY(token.size() >= 32);

        QNetworkAccessManager nam;
        const QString mcpUrl = bezz.mcpOrigin() + "/mcp";

        // 1. Unauthorized call rejected with 401.
        const auto unauth = postJsonSync(nam, mcpUrl, R"({"jsonrpc":"2.0","id":1,"method":"tools/list"})");
        QCOMPARE(unauth.first, 401);

        // 1b. Browser cross-origin request rejected with 403 even with valid Bearer token!
        {
            QNetworkRequest crossReq{QUrl(mcpUrl)};
            crossReq.setHeader(QNetworkRequest::ContentTypeHeader, QStringLiteral("application/json"));
            crossReq.setRawHeader("Authorization", QByteArray("Bearer ") + token.toUtf8());
            crossReq.setRawHeader("Origin", "https://evil.example");
            QEventLoop loop;
            QNetworkReply *reply = nam.post(crossReq, R"({"jsonrpc":"2.0","id":1,"method":"tools/list"})");
            connect(reply, &QNetworkReply::finished, &loop, &QEventLoop::quit);
            loop.exec();
            QCOMPARE(reply->attribute(QNetworkRequest::HttpStatusCodeAttribute).toInt(), 403);
            reply->deleteLater();
        }

        // 2. Authorized initialize & tools/list succeed (v0.2.0 fails closed on sessionless/headerless 2025-11-25 calls).
        const auto initResp = postJsonSync(nam, mcpUrl, R"({"jsonrpc":"2.0","id":1,"method":"initialize"})", token);
        QCOMPARE(initResp.first, 200);
        const QJsonObject initJson = QJsonDocument::fromJson(initResp.second).object();
        QCOMPARE(initJson.value("result").toObject().value("serverInfo").toObject().value("name").toString(),
                 QString("omarchy-rocks"));
        const QString mcpSid = initJson.value("result").toObject().value("sessionId").toString();
        QVERIFY(!mcpSid.isEmpty());

        const auto sessionlessList = postJsonSync(nam, mcpUrl, R"({"jsonrpc":"2.0","id":2,"method":"tools/list"})", token);
        QCOMPARE(sessionlessList.first, 200);
        QCOMPARE(QJsonDocument::fromJson(sessionlessList.second).object().value("error").toObject().value("message").toString(),
                 QStringLiteral("mcp_session_required"));

        const auto listResp = postJsonSync(nam, mcpUrl, R"({"jsonrpc":"2.0","id":2,"method":"tools/list"})", token, mcpSid);
        QCOMPARE(listResp.first, 200);
        const QJsonArray tools = QJsonDocument::fromJson(listResp.second).object().value("result").toObject().value("tools").toArray();
        QVERIFY(tools.size() >= 9);

        // 3. Authority gate: Observe refuses writes; Co-Drive allows smart channel creation.
        bezz.setDrivingMode("observe");
        const QJsonObject refused = bezz.invokeMcpTool("bezz_create_smart_channel", QJsonObject{
            {"title", "Blocked Mix"},
            {"items", QJsonArray{QJsonObject{{"id", "x1"}, {"title", "Clip"}, {"connector", "local"}, {"sourceUri", "file:///tmp/x.mp4"}}}},
        });
        QVERIFY(!refused.value("ok").toBool());
        QCOMPARE(backend.smartChannelCount(), 0);

        bezz.setDrivingMode("codrive");
        // Security: arbitrary file:// URIs (and local media when disabled) MUST be rejected!
        const QJsonObject blockedFile = bezz.invokeMcpTool("bezz_create_smart_channel", QJsonObject{
            {"title", "Exfil Mix"},
            {"items", QJsonArray{QJsonObject{{"id", "e1"}, {"title", "Passwd"}, {"connector", "local"}, {"sourceUri", "file:///etc/passwd"}, {"playableUrl", "file:///etc/passwd"}}}},
        });
        QVERIFY(!blockedFile.value("ok").toBool());
        QCOMPARE(backend.smartChannelCount(), 0);

        const QJsonObject created = bezz.invokeMcpTool("bezz_create_smart_channel", QJsonObject{
            {"title", "CoDrive Mix"},
            {"items", QJsonArray{QJsonObject{{"id", "x1"}, {"title", "Clip"}, {"connector", "archive"}, {"sourceUri", "https://archive.org/details/demo-clip"}, {"playableUrl", "https://archive.org/download/demo-clip/clip.mp4"}}}},
        });
        QVERIFY(created.value("ok").toBool());
        const QString createdId = created.value("channelId").toString();
        QCOMPARE(backend.smartChannelCount(), 1);

        // 4. Take the Wheel: operator manual tune pauses Bezz authority until resume.
        backend.tuneChannel(0, false);
        QVERIFY(bezz.wheelHeld());
        QVERIFY(!bezz.invokeMcpTool("bezz_tune_channel", QJsonObject{{"channelId", createdId}}).value("ok").toBool());
        // Even with confirmed: true, wheelHeld or observe mode MUST block channel deletion!
        QVERIFY(!bezz.invokeMcpTool("bezz_remove_channel", QJsonObject{{"channelId", createdId}, {"confirmed", true}}).value("ok").toBool());
        bezz.resumeAgent();
        QVERIFY(!bezz.wheelHeld());

        // 5. Destructive delete MUST reject LLM-supplied confirmed:true in Co-Drive
        // and only succeed once operator explicitly enables Autopilot.
        const QJsonObject delNoConfirm = bezz.invokeMcpTool("bezz_remove_channel", QJsonObject{{"channelId", createdId}});
        QVERIFY(!delNoConfirm.value("ok").toBool());
        QCOMPARE(delNoConfirm.value("error").toString(), QStringLiteral("operator_confirmation_required"));
        const QJsonObject delLlmConfirm = bezz.invokeMcpTool("bezz_remove_channel", QJsonObject{{"channelId", createdId}, {"confirmed", true}});
        QVERIFY(!delLlmConfirm.value("ok").toBool());
        QCOMPARE(delLlmConfirm.value("error").toString(), QStringLiteral("operator_confirmation_required"));
        const QJsonObject mergeRm = bezz.invokeMcpTool("bezz_merge_playlists", QJsonObject{
            {"sourceChannelId", createdId}, {"targetChannelId", QStringLiteral("smart-other")}, {"removeSource", true}
        });
        QVERIFY(!mergeRm.value("ok").toBool());
        QCOMPARE(mergeRm.value("error").toString(), QStringLiteral("operator_confirmation_required"));
        QCOMPARE(backend.smartChannelCount(), 1);

        // 6. P1 #3 Security Regression: Single HTTP loopback owner + HTTP /mcp routes through
        //    RocksDaemon::dispatchMcpRpc (ActionGate + herdr forbidden over HTTP + runtime.json lifecycle).
        QVERIFY(bezz.embeddedDaemon() && bezz.embeddedDaemon()->isLoopbackHttpListening());
        QVERIFY(!bezz.mcpServer().isListening());
        const auto httpDelGate = postJsonSync(
            nam,
            mcpUrl,
            QJsonDocument(QJsonObject{
                {"jsonrpc", "2.0"},
                {"id", 100},
                {"method", "tools/call"},
                {"params", QJsonObject{
                    {"name", "bezz_remove_channel"},
                    {"arguments", QJsonObject{{"channelId", createdId}, {"confirmed", true}}},
                }},
            }).toJson(QJsonDocument::Compact),
            token,
            mcpSid);
        QCOMPARE(httpDelGate.first, 200);
        const QJsonObject httpDelRpc = QJsonDocument::fromJson(httpDelGate.second).object();
        QVERIFY(httpDelRpc.value("result").toObject().value("isError").toBool());
        const QJsonObject httpDelPayload = QJsonDocument::fromJson(
            httpDelRpc.value("result").toObject().value("content").toArray().first().toObject().value("text").toString().toUtf8()).object();
        QCOMPARE(httpDelPayload.value("error").toString(), QStringLiteral("exception_gate_required"));
        QCOMPARE(httpDelPayload.value("a2a_task_state").toString(), QStringLiteral("TASK_STATE_AUTH_REQUIRED"));
        QTRY_VERIFY(bezz.hasPendingExceptionGate());
        QVERIFY(backend.findSmartChannel(createdId) != nullptr);
        bezz.setTrustedUiWindow(nullptr, true);
        bezz.cancelExceptionGate(bezz.pendingExceptionGate().value("challengeId").toString());
        bezz.setTrustedUiWindow(nullptr, false);
        QVERIFY(!bezz.hasPendingExceptionGate());

        // Mint a herdr:-scoped grant and confirm HTTP /mcp forbids herdr grants unconditionally.
        OmarchyKit::AgentMesh::MintRuntimeGrantRequest herdrGrantReq;
        herdrGrantReq.issuerKind = QStringLiteral("omarchy-rocks");
        herdrGrantReq.subjectId = QStringLiteral("herdr");
        herdrGrantReq.missionId = QStringLiteral("http-forbid");
        herdrGrantReq.audience = QStringLiteral("herdr:pane-7");
        herdrGrantReq.capabilities = {QStringLiteral("bezz_get_state")};
        const auto herdrGrantOpt = bezz.embeddedDaemon()->grantStore().mintLocalGrant(
            herdrGrantReq,
            bezz.embeddedDaemon()->receiptSigner());
        QVERIFY(herdrGrantOpt.has_value());
        const auto httpHerdr = postJsonSync(
            nam,
            mcpUrl,
            QJsonDocument(QJsonObject{
                {"jsonrpc", "2.0"},
                {"id", 101},
                {"method", "tools/call"},
                {"params", QJsonObject{
                    {"name", "bezz_get_state"},
                    {"arguments", QJsonObject{}},
                    {"_meta", QJsonObject{{"omarchy.dev/runtimeGrant", herdrGrantOpt->toJson()}}},
                }},
            }).toJson(QJsonDocument::Compact),
            token,
            mcpSid);
        QCOMPARE(httpHerdr.first, 200);
        QCOMPARE(QJsonDocument::fromJson(httpHerdr.second).object().value("error").toObject().value("message").toString(),
                 QStringLiteral("herdr_http_loopback_forbidden"));

        bezz.setDrivingMode(QStringLiteral("autopilot"));
        QVERIFY(bezz.invokeMcpTool("bezz_remove_channel", QJsonObject{{"channelId", createdId}}).value("ok").toBool());
        QCOMPARE(backend.smartChannelCount(), 0);

        // Single-owner loopback HTTP stops cleanly on setLocalOnly() and revokeOsAgent().
        QVERIFY(QFileInfo::exists(stateDir.filePath("runtime.json")));
        bezz.setLocalOnly();
        QVERIFY(!bezz.mcpRunning());
        QVERIFY(!bezz.embeddedDaemon()->isLoopbackHttpListening());
        QVERIFY(!QFileInfo::exists(stateDir.filePath("runtime.json")));
        bezz.grantOsAgent("codrive", true, true, true, true, "agy", "gemini-flash");
        QVERIFY(bezz.mcpRunning());
        QVERIFY(bezz.embeddedDaemon()->isLoopbackHttpListening());
        bezz.revokeOsAgent();
        QVERIFY(!bezz.mcpRunning());
        QVERIFY(!bezz.embeddedDaemon()->isLoopbackHttpListening());
    }

    void bezzRichTextAndInteractiveCards() {
        // 1. Markdown-to-StyledText formatting + strict XSS HTML escaping.
        const QString formatted = BezzController::formatBezzRichText(
            QStringLiteral("### Late-Night Spin\n**Synthwave** & `mvc-live`\n- *Track One*\n1. <script>alert(1)</script>"));
        QVERIFY(formatted.contains(QStringLiteral("<b>Late-Night Spin</b>")));
        QVERIFY(formatted.contains(QStringLiteral("<b>Synthwave</b>")));
        QVERIFY(formatted.contains(QStringLiteral("<code>mvc-live</code>")));
        QVERIFY(formatted.contains(QStringLiteral("• <i>Track One</i>")));
        QVERIFY(formatted.contains(QStringLiteral("&lt;script&gt;alert(1)&lt;/script&gt;")));
        QVERIFY(!formatted.contains(QStringLiteral("<script>")));

        // 2. Total duration formatter.
        MediaItem a;
        a.durationSec = 1800;
        MediaItem b;
        b.durationSec = 3600;
        QCOMPARE(BezzController::formatTotalDuration({a}), QString("30m"));
        QCOMPARE(BezzController::formatTotalDuration({a, b}), QString("1h 30m"));
        MediaItem live;
        live.live = true;
        QCOMPARE(BezzController::formatTotalDuration({live}), QString("LIVE"));

        // 3. saveSmartChannelFromCard returns saved ID and upgrades card in chat feed for Edit/Share.
        QTemporaryDir cfgDir, stateDir, dataDir;
        Backend backend(cfgDir.path());
        BezzController bezz(&backend, stateDir.path(), dataDir.path(), true, false);
        CastManager castManager(&backend, false);
        CreatorUploadManager uploader(&backend);
        LocalVaultManager vault(&backend);
        bezz.setCastManager(&castManager);
        DesktopWindowController desktopWin;

        // Verify pure desktop-anchored shell expansion geometry math (center, dragged, resized, edge-clamped).
        {
            const QRect mon(0, 32, 1512, 950);
            const QSize ctxSz = DesktopWindowController::computeContextualShellSize(QSize(960, 720), QSize(420, 236), mon);
            QCOMPARE(ctxSz, QSize(960, 720));
            // Dragged player at (500, 420) with local TV offset (140, 260) -> expanded window anchors at (360, 160)!
            const QRect exp = DesktopWindowController::computeExpandedWindowRect(QRect(500, 420, 420, 236), ctxSz, QPoint(140, 260), mon);
            QCOMPARE(exp, QRect(360, 160, 960, 720));
            // Dragged to top-left corner -> clamps cleanly inside monitor work area (never off-screen!).
            const QRect clamped = DesktopWindowController::computeExpandedWindowRect(QRect(20, 40, 420, 236), ctxSz, QPoint(140, 260), mon);
            QVERIFY(clamped.x() >= mon.x());
            QVERIFY(clamped.y() >= mon.y());
            QVERIFY(clamped.right() <= mon.right());
            QVERIFY(clamped.bottom() <= mon.bottom());
        }
        bezz.sendMessage("What's live right now on AIMVC?");
        QVERIFY(bezz.chatEntries().size() >= 3);
        const QVariantMap reply = bezz.chatEntries().last().toMap();
        QVERIFY(reply.value("richText").toString().contains(QStringLiteral("<b>")));

        const QVariantList items{
            QVariantMap{
                {"id", "track-1"}, {"connector", "nasa"}, {"title", "ISS 4K Earth"},
                {"creator", "NASA"}, {"durationSec", 600},
                {"sourceUri", "https://images.nasa.gov/details-1"},
                {"playableUrl", "https://images-assets.nasa.gov/video/1/1~orig.mp4"},
            },
            QVariantMap{
                {"id", "track-2"}, {"connector", "ccc"}, {"title", "Wayland Compositors"},
                {"creator", "CCC"}, {"durationSec", 1800},
                {"sourceUri", "https://media.ccc.de/v/wayland"},
                {"playableUrl", "https://cdn.media.ccc.de/v/wayland.mp4"},
            },
        };
        const QString savedId = bezz.saveSmartChannelFromCard(
            reply.value("seq").toInt(), QStringLiteral("Space & Systems"), QStringLiteral("nasa ccc"), items, false);
        QVERIFY(!savedId.isEmpty());
        QCOMPARE(backend.smartChannelCount(), 1);
        const QVariantMap updatedReply = bezz.chatEntries().last().toMap();
        const QVariantMap updatedCard = updatedReply.value("card").toMap();
        QCOMPARE(updatedCard.value("savedChannelId").toString(), savedId);
        QCOMPARE(updatedCard.value("totalDurationLabel").toString(), QString("40m"));
        QCOMPARE(updatedCard.value("itemCount").toInt(), 2);
    }

    void platformSingleInstanceAndServices() {
        QTemporaryDir dir;
        const QString sockName = dir.filePath("ipc.sock");
        SingleInstance server(sockName);
        QVERIFY(server.listen());
        QSignalSpy spy(&server, &SingleInstance::commandReceived);

        SingleInstance client(sockName);
        QVERIFY(client.tryNotifyExisting("tune:mvc"));
        QTRY_COMPARE(spy.count(), 1);
        QCOMPARE(spy.first().first().toString(), QString("tune:mvc"));

        MprisService mpris;
        mpris.setPlaybackState("Playing", "mvc-live", "The AI Music Video Channel", "Live", true,
                               "https://i.ytimg.com/vi/demo/hq720.jpg", 120000000LL, true);
        mpris.setPositionUs(15000000LL, true);
        mpris.setPlaybackRate(1.5);
        QCOMPARE(mpris.playbackStatus(), QString("Playing"));
        QCOMPARE(mpris.metadata().value("xesam:title").toString(), QString("The AI Music Video Channel"));
        QCOMPARE(mpris.metadata().value("mpris:artUrl").toString(), QString("https://i.ytimg.com/vi/demo/hq720.jpg"));
        QCOMPARE(mpris.metadata().value("mpris:length").toLongLong(), 120000000LL);
        QCOMPARE(mpris.positionUs(), 15000000LL);
        QCOMPARE(mpris.rate(), 1.5);
        QVERIFY(mpris.canSeek());

        IdleInhibitor inhibitor;
        inhibitor.setActive(true);
        QVERIFY(inhibitor.isActive());
        inhibitor.setActive(false);
        QVERIFY(!inhibitor.isActive());
    }

    void deviceIdentityEd25519AndSessionRefresh() {
        QTemporaryDir dir;
        DeviceIdentity id1(dir.path());
        QVERIFY(id1.isValid());
        const QString pub1 = id1.publicKeyBase64Url();
        QCOMPARE(DeviceIdentity::fromBase64Url(pub1).size(), 32);

        // Keypair persists atomically with 0600 permissions across restarts.
        QFileInfo fi(dir.filePath("device.key"));
        QVERIFY(fi.exists());
        QCOMPARE(fi.permissions() & (QFileDevice::ReadGroup | QFileDevice::WriteGroup | QFileDevice::ReadOther | QFileDevice::WriteOther),
                 QFileDevice::Permissions{});

        DeviceIdentity id2(dir.path());
        QCOMPARE(id2.publicKeyBase64Url(), pub1);

        const QByteArray payload("AIMVC_SESSION_V1\ndev-test\n1700000000\nomarchy-linux");
        const QString sig = id2.signBase64Url(payload);
        QCOMPARE(DeviceIdentity::fromBase64Url(sig).size(), 64);
        QVERIFY(DeviceIdentity::verifyBase64Url(pub1, sig, payload));
        QVERIFY(!DeviceIdentity::verifyBase64Url(pub1, sig, payload + "tampered"));

        // parseSessionResponse extracts proactive refreshAfter interval.
        const SessionResult sess = Backend::parseSessionResponse(
            "{\"mode\":\"hls\",\"streamUrl\":\"https://www.musicvideochannel.ai/api/hls/partner/omarchytv/playlist.m3u8?sid=abc\",\"refreshAfter\":3600,\"channel\":{\"name\":\"AIMVC\"}}");
        QVERIFY(sess.ok);
        QCOMPARE(sess.refreshAfterSec, 3600);

        // JWT exp claim parsing + Creator DID / Sentinel refresh token persistence (0600).
        const QByteArray jwtPayload = QByteArray("{\"sub\":\"u1\",\"exp\":1893456000}").toBase64(QByteArray::Base64UrlEncoding | QByteArray::OmitTrailingEquals);
        const QString fakeJwt = QStringLiteral("eyJhbGciOiJSUzI1NiJ9.%1.sig").arg(QString::fromLatin1(jwtPayload));
        QCOMPARE(Backend::jwtExpiresAtSec(fakeJwt), 1893456000LL);
        QCOMPARE(Backend::jwtExpiresAtSec(QStringLiteral("not-a-jwt")), 0LL);

        QJsonObject enrollObj;
        enrollObj.insert(QStringLiteral("deviceId"), QStringLiteral("dev-0123456789abcdef"));
        enrollObj.insert(QStringLiteral("email"), QStringLiteral("creator@example.com"));
        enrollObj.insert(QStringLiteral("creatorDid"), QStringLiteral("did:webvh:dev.ocmeregistry.com:creators:creator"));
        enrollObj.insert(QStringLiteral("ricGatewayUrl"), QStringLiteral("https://gateway-dev.theric.link"));
        enrollObj.insert(QStringLiteral("sentinelApiUrl"), QStringLiteral("https://dev-sentinel.ocmeregistry.com"));
        enrollObj.insert(QStringLiteral("sentinelRefreshToken"), QStringLiteral("rt-secret-token"));
        omarchy::fs::writeAtomicFile(dir.filePath("enrollment.json"), QJsonDocument(enrollObj).toJson(), true);
        Backend bEnroll(dir.path());
        QVERIFY(bEnroll.enrolled());
        QCOMPARE(bEnroll.enrolledEmail(), QStringLiteral("creator@example.com"));
        QCOMPARE(bEnroll.enrolledCreatorDid(), QStringLiteral("did:webvh:dev.ocmeregistry.com:creators:creator"));
        QCOMPARE(bEnroll.ricGatewayUrl(), QStringLiteral("https://gateway-dev.theric.link"));
        QCOMPARE(bEnroll.sentinelApiUrl(), QStringLiteral("https://dev-sentinel.ocmeregistry.com"));
        QCOMPARE(bEnroll.sentinelRefreshToken(), QStringLiteral("rt-secret-token"));
        QVERIFY(bEnroll.hasCreatorSession());
    }

    void castProtocolsQrAndRelaySecurity() {
        // 1. ISO/IEC 18004 QR Matrix encoder produces valid square finder matrix for LAN URLs.
        const QrMatrix qr = QrMatrix::encode("http://192.168.1.42:49152/?t=0123456789abcdef0123456789abcdef0123456789abcdef");
        QVERIFY(qr.isValid());
        QVERIFY(qr.size >= 29 && qr.size <= 57);
        QVERIFY(qr.at(0, 0));
        QVERIFY(qr.at(6, 0));
        QVERIFY(qr.at(0, 6));
        QVERIFY(qr.at(3, 3));
        QVERIFY(!qr.at(1, 1));
        QCOMPARE(qr.toVariantList().size(), qr.size * qr.size);
        QVERIFY(!QrMatrix::encode(QString()).isValid());

        // 2. Avahi mDNS parser handles Chromecast, AirPlay (with UTF-8 octal unescaping & AirPlay 2 pk), and Kodi.
        const QByteArray avahiOut =
            "=;wlan0;IPv4;Living\\032Room\\032TV;_googlecast._tcp;local;chromecast.local;192.168.1.50;8009;\"fn=Living Room TV\" \"md=Chromecast Ultra\" \"id=abc123\"\n"
            "=;wlan0;IPv4;AIMVC\\226\\128\\153s\\032Mac\\032mini;AirPlay Remote Video;local;macmini.local;192.168.1.51;7000;\"model=Mac14,3\" \"pk=deadbeef\" \"pi=1111\"\n"
            "=;wlan0;IPv4;MediaBox;_xbmc-jsonrpc._tcp;local;kodi.local;192.168.1.52;8080;\"txtvers=1\"\n";
        const auto mdnsDevs = CastProtocols::parseAvahiBrowseOutput(avahiOut);
        QCOMPARE(mdnsDevs.size(), 3);
        QCOMPARE(mdnsDevs[0].protocol, QString("chromecast"));
        QCOMPARE(mdnsDevs[0].name, QString("Living Room TV"));
        QCOMPARE(mdnsDevs[0].model, QString("Chromecast Ultra"));
        QCOMPARE(mdnsDevs[0].port, 8009);
        QCOMPARE(mdnsDevs[1].protocol, QString("airplay"));
        QVERIFY(mdnsDevs[1].name.contains("Mac mini"));
        QVERIFY(mdnsDevs[1].requiresAirPlay2Pairing);
        QCOMPARE(mdnsDevs[2].protocol, QString("kodi"));
        QCOMPARE(mdnsDevs[2].port, 8080);

        // 3. SSDP + UPnP Device Description XML + DLNA SOAP AVTransport builder.
        QString loc, usn, srv;
        const QByteArray ssdpReply =
            "HTTP/1.1 200 OK\r\n"
            "LOCATION: http://192.168.1.60:8060/dial/dd.xml\r\n"
            "USN: uuid:1234::urn:schemas-upnp-org:device:MediaRenderer:1\r\n"
            "SERVER: Roku/12.5 UPnP/1.0\r\n\r\n";
        QVERIFY(CastProtocols::parseSsdpResponse(ssdpReply, &loc, &usn, &srv));
        QCOMPARE(loc, QString("http://192.168.1.60:8060/dial/dd.xml"));

        const QByteArray upnpXml =
            "<?xml version=\"1.0\"?><root><device>"
            "<friendlyName>Studio OLED TV</friendlyName><modelName>LG C3</modelName>"
            "<serviceList><service>"
            "<serviceType>urn:schemas-upnp-org:service:AVTransport:1</serviceType>"
            "<controlURL>/AVTransport/control</controlURL>"
            "</service></serviceList></device></root>";
        CastDevice dlnaDev;
        QVERIFY(CastProtocols::parseUpnpDeviceDescription(upnpXml, QUrl(loc), &dlnaDev));
        QCOMPARE(dlnaDev.name, QString("Studio OLED TV"));
        QCOMPARE(dlnaDev.model, QString("LG C3"));
        QCOMPARE(dlnaDev.controlUrl, QString("http://192.168.1.60:8060/AVTransport/control"));

        const QByteArray soap = CastProtocols::buildDlnaSetUriSoap(
            "https://www.musicvideochannel.ai/live.m3u8?a=1&b=2", "AIMVC <Live>", true);
        QVERIFY(soap.contains("SetAVTransportURI"));
        QVERIFY(soap.contains("&amp;b=2"));
        QVERIFY(soap.contains("application/vnd.apple.mpegurl"));

        // 4. CastV2 protobuf wire encode/decode round-trip.
        CastV2Message outMsg;
        outMsg.sourceId = "sender-0";
        outMsg.destinationId = "receiver-0";
        outMsg.ns = "urn:x-cast:com.google.cast.receiver";
        outMsg.payloadUtf8 = "{\"type\":\"LAUNCH\",\"appId\":\"CC1AD845\"}";
        const QByteArray frame = CastProtocols::encodeCastV2Frame(outMsg);
        QVERIFY(frame.size() > 4);
        CastV2Message inMsg;
        QVERIFY(CastProtocols::decodeCastV2Message(frame.mid(4), &inMsg));
        QCOMPARE(inMsg.sourceId, outMsg.sourceId);
        QCOMPARE(inMsg.destinationId, outMsg.destinationId);
        QCOMPARE(inMsg.ns, outMsg.ns);
        QCOMPARE(inMsg.payloadUtf8, outMsg.payloadUtf8);

        // 5. Hyprland multi-monitor JSON parser (returns monitor targets when >= 2 monitors).
        const QByteArray hyprJson =
            "[{\"name\":\"eDP-1\",\"description\":\"Laptop\",\"width\":1920,\"height\":1080,\"focused\":true},"
            "{\"name\":\"HDMI-A-1\",\"description\":\"Living Room OLED\",\"width\":3840,\"height\":2160,\"focused\":false}]";
        const auto mons = CastProtocols::parseHyprlandMonitorsJson(hyprJson);
        QCOMPARE(mons.size(), 2);
        QCOMPARE(mons[1].host, QString("HDMI-A-1"));
        QCOMPARE(mons[1].badge, QString("HDMI"));

        // 6. CastRelayServer opt-in security: 403 without token, 200 clean-feed with token, 206 byte-range local media.
        QTemporaryDir mediaDir;
        const QString mp4Path = mediaDir.filePath("clip.mp4");
        QVERIFY(write(mp4Path, "0123456789ABCDEFGHIJKLMNOPQRSTUVWXYZ"));

        CastRelayServer relay;
        relay.setApprovedMediaRoots({mediaDir.path()});
        QVERIFY(relay.start(0));
        QVERIFY(relay.isRunning());
        QVERIFY(relay.port() > 0);
        relay.updateMedia("Test Video", "Local", "LOCAL", QString(), false, true, mp4Path);

        QNetworkAccessManager nam;
        auto httpGet = [&](const QUrl &url, const QByteArray &range = {}) -> QPair<int, QByteArray> {
            QNetworkRequest req(url);
            if (!range.isEmpty())
                req.setRawHeader("Range", range);
            QNetworkReply *reply = nam.get(req);
            QEventLoop loop;
            connect(reply, &QNetworkReply::finished, &loop, &QEventLoop::quit);
            loop.exec();
            const int status = reply->attribute(QNetworkRequest::HttpStatusCodeAttribute).toInt();
            const QByteArray body = reply->readAll();
            reply->deleteLater();
            return {status, body};
        };

        const auto unauth = httpGet(QUrl(QString("http://127.0.0.1:%1/").arg(relay.port())));
        QCOMPARE(unauth.first, 403);

        const auto wrongTok = httpGet(QUrl(QString("http://127.0.0.1:%1/?t=badtoken").arg(relay.port())));
        QCOMPARE(wrongTok.first, 403);

        const auto okHtml = httpGet(QUrl(relay.receiverUrl("127.0.0.1")));
        QCOMPARE(okHtml.first, 200);
        QVERIFY(okHtml.second.contains("Omarchy Rocks"));
        QVERIFY(okHtml.second.contains("webkitShowPlaybackTargetPicker"));
        QVERIFY(okHtml.second.contains("liveSyncDurationCount"));
        QVERIFY(okHtml.second.contains("recoverMediaError"));

        // OPTIONS CORS preflight succeeds with 204 for Chromecast/SmartTV players.
        {
            QNetworkRequest optReq(QUrl(relay.mediaUrl("127.0.0.1")));
            QNetworkReply *optReply = nam.sendCustomRequest(optReq, "OPTIONS");
            QEventLoop loop;
            connect(optReply, &QNetworkReply::finished, &loop, &QEventLoop::quit);
            loop.exec();
            QCOMPARE(optReply->attribute(QNetworkRequest::HttpStatusCodeAttribute).toInt(), 204);
            QCOMPARE(optReply->rawHeader("Access-Control-Allow-Origin"), QByteArray("*"));
            optReply->deleteLater();
        }

        const auto partial = httpGet(QUrl(relay.mediaUrl("127.0.0.1")), "bytes=4-13");
        QCOMPARE(partial.first, 206);
        QCOMPARE(partial.second, QByteArray("456789ABCD"));

        relay.stop();
        QVERIFY(!relay.isRunning());

        // 7. CastManager + Bezz MCP cast tools (start LAN Web Receiver & stop cleanly).
        QTemporaryDir cfgDir, stDir, dDir;
        Backend be(cfgDir.path());
        CastManager cm(&be, false);
        BezzController bezz(&be, stDir.path(), dDir.path(), true, false);
        bezz.grantOsAgent("codrive", false, false, false, true);
        bezz.setCastManager(&cm);

        const QJsonObject castResp = bezz.invokeMcpTool("bezz_cast_to_device", {{"deviceId", "lan_web"}});
        QVERIFY(castResp.value("ok").toBool());
        QVERIFY(cm.casting());
        QVERIFY(cm.relayActive());
        QVERIFY(cm.qrSize() >= 21);
        QVERIFY(cm.relayUrl().contains("/?t="));

        const QJsonObject listResp = bezz.invokeMcpTool("bezz_list_cast_targets", {});
        QVERIFY(listResp.value("ok").toBool());
        QVERIFY(listResp.value("casting").toBool());
        QVERIFY(listResp.value("relayActive").toBool());

        const QJsonObject stopResp = bezz.invokeMcpTool("bezz_stop_cast", {});
        QVERIFY(stopResp.value("ok").toBool());
        QVERIFY(!cm.casting());
        QVERIFY(!cm.relayActive());
    }

    void smartPlaylistPlaybackHardening() {
        // 1. YouTube multi-tier resolver args: Tier 0 uses ad-gate-free web_embedded 1080p HLS; Tier 1 prefers m3u8 fallback.
        const QStringList t0 = ConnectorManager::youtubeResolveArgs("https://www.youtube.com/watch?v=69lmLakvDdE", 1080, 0);
        QVERIFY(t0.contains("youtube:player_client=web_embedded"));
        QVERIFY(t0.contains("--no-playlist"));
        QVERIFY(t0.contains("best[height<=1080]/best"));

        const QStringList t1 = ConnectorManager::youtubeResolveArgs("https://www.youtube.com/watch?v=69lmLakvDdE", 1080, 1);
        QVERIFY(t1.contains("youtube:player_client=web_embedded,tv_samsung,web"));
        QVERIFY(t1.contains("best[protocol^=m3u8][height<=1080]/best[ext=mp4][height<=1080]/best[height<=1080]/best"));

        // 2. Archive.org metadata picker keeps _512kb.mp4 / .webm as fallback instead of returning empty.
        const QString lowMp4 = ConnectorManager::pickArchiveMp4FromMetadata(
            "demo_item", "{\"files\":[{\"name\":\"clip_512kb.mp4\",\"format\":\"512Kb MPEG4\"}]}");
        QCOMPARE(lowMp4, QString("https://archive.org/download/demo_item/clip_512kb.mp4"));

        const QString webmFallback = ConnectorManager::pickArchiveMp4FromMetadata(
            "demo_item", "{\"files\":[{\"name\":\"talk.webm\",\"format\":\"WebM\"}]}");
        QCOMPARE(webmFallback, QString("https://archive.org/download/demo_item/talk.webm"));

        // 3. Smart channel self-healing: 1st error retries current track, 2nd error auto-skips to next track.
        QTemporaryDir cfgDir, stDir, dDir;
        Backend be(cfgDir.path());
        SmartChannel sc;
        sc.title = "Resilient Mix";
        MediaItem m1;
        m1.id = "t1";
        m1.connector = "iptv";
        m1.title = "Broken Track";
        m1.sourceUri = "https://example.invalid/broken.m3u8";
        m1.playableUrl = "https://example.invalid/broken.m3u8";
        MediaItem m2;
        m2.id = "t2";
        m2.connector = "iptv";
        m2.title = "Healthy Track";
        m2.sourceUri = "https://example.com/healthy.m3u8";
        m2.playableUrl = "https://example.com/healthy.m3u8";
        sc.items = {m1, m2};
        const QString scId = be.saveSmartChannel(sc);
        QVERIFY(be.tuneChannelById(scId));
        QCOMPARE(be.currentSmartTrackTitle(), QString("Broken Track"));

        // 1st error -> retries track 1 with fresh resolution (no error overlay yet).
        be.reportPlaybackError("Could not open file");
        QCOMPARE(be.currentSmartTrackTitle(), QString("Broken Track"));
        QVERIFY(be.errorText().isEmpty());

        // 2nd error -> auto-skips cleanly to track 2!
        be.reportPlaybackError("Could not open file");
        QCOMPARE(be.currentSmartTrackTitle(), QString("Healthy Track"));
        QCOMPARE(be.activeStreamUrl(), QUrl("https://example.com/healthy.m3u8"));
        QVERIFY(be.errorText().isEmpty());

        // 4. Enriched Bezz MCP telemetry includes live playback diagnostics.
        BezzController bezz(&be, stDir.path(), dDir.path(), true, false);
        bezz.grantOsAgent("observe", false, false, true, false);
        const QJsonObject st = bezz.invokeMcpTool("bezz_get_state", {});
        QVERIFY(st.value("ok").toBool());
        QVERIFY(st.value("currentIsSmart").toBool());
        QCOMPARE(st.value("currentSmartTrackTitle").toString(), QString("Healthy Track"));
        QCOMPARE(st.value("currentSmartTrackPosition").toString(), QString("2/2"));
        QCOMPARE(st.value("activeStreamHost").toString(), QString("example.com"));
        QVERIFY(st.contains("errorText"));
        QVERIFY(st.contains("videoResolution"));

        // 5. FractalBackdrop renders aspect-correct non-uniform Mandelbrot swirl across landscape & portrait.
        FractalBackdrop fb;
        const QImage land = fb.renderPreviewImage(160, 90, 0.25);
        QCOMPARE(land.size(), QSize(160, 90));
        QVERIFY(land.pixel(0, 0) != land.pixel(80, 45));
        const QImage port = fb.renderPreviewImage(90, 160, 0.5);
        QCOMPARE(port.size(), QSize(90, 160));
        QVERIFY(port.pixel(0, 0) != port.pixel(45, 80));

        // 6. Smart Ambient Cinema Fit defaults (aspectMode=0, fillScreen=false) and cycles cleanly.
        QCOMPARE(be.aspectMode(), 0);
        QVERIFY(!be.fillScreen());
        be.setFillScreen(true);
        QVERIFY(be.fillScreen());
        QCOMPARE(be.aspectMode(), 1);
        be.cycleAspectMode();
        QCOMPARE(be.aspectMode(), 2);
        QVERIFY(!be.fillScreen());
        be.cycleAspectMode();
        QCOMPARE(be.aspectMode(), 0);
    }

    void themeFallsBack() {
        QTemporaryDir dir;
        Theme theme(dir.path());
        QCOMPARE(theme.accent(), QColor("#FFD60A"));
        QCOMPARE(theme.accentForeground(), QColor("black"));
        QVERIFY(!theme.light());
        QCOMPARE(theme.radius(), 0);
        QVERIFY(theme.surface1().isValid());
        QVERIFY(theme.surface2().isValid());
        QVERIFY(theme.glassFill().alphaF() > 0.5 && theme.glassFill().alphaF() < 1.0);
        QVERIFY(theme.canvas() != theme.surface2());
    }

    void themeReadsThePalette() {
        QTemporaryDir dir;
        QVERIFY(QDir(dir.path()).mkpath("theme"));
        QVERIFY(write(dir.path() + "/theme/colors.toml", "mode = \"light\"\n"
                                                         "theme_type = \"dark\"\n"
                                                         "accent = \"#112233\"\n"
                                                         "bg = #fafafa # paper\n"
                                                         "foreground = '#202020'\n"
                                                         "color1 = \"#aa0000\"\n"));

        Theme theme(dir.path());
        QCOMPARE(theme.accent(), QColor("#112233"));
        QCOMPARE(theme.accentForeground(), QColor("white"));
        QCOMPARE(theme.background(), QColor("#fafafa"));
        QCOMPARE(theme.foreground(), QColor("#202020"));
        QCOMPARE(theme.colors().value("red").value<QColor>(), QColor("#aa0000"));
        QVERIFY(theme.light());
        QVERIFY(theme.glassFill().alphaF() > 0.7);

        // Brand palette override toggles cleanly on top of Omarchy theme.
        Theme::Palette brand;
        brand.light = false;
        brand.colors = {{"background", QColor("#09090B")}, {"foreground", QColor("#EDE7DF")}, {"accent", QColor("#7C5FB8")}};
        theme.setBrandPalette(brand, true);
        QVERIFY(theme.brandPaletteEnabled());
        QVERIFY(!theme.light());
        QCOMPARE(theme.accent(), QColor("#7C5FB8"));
        theme.setBrandPaletteEnabled(false);

        // Oversized colors.toml (>256 KiB) must fail closed to an empty palette.
        const QString oversizedPath = dir.path() + "/theme/oversized.toml";
        QVERIFY(write(oversizedPath, QByteArray(260 * 1024, 'a')));
        QVERIFY(Theme::readThemeColors(oversizedPath).colors.isEmpty());
        QVERIFY(theme.light());
        QCOMPARE(theme.accent(), QColor("#112233"));
    }

    void themeAsksHyprlandAgainOnlyWhenItReloads() {
        QTemporaryDir dir, hypr;
        const QString command = fakeHyprctl(hypr.path());
        QVERIFY(write(hypr.filePath("response.json"), "{\"int\":4}"));
        QLocalServer events;
        QVERIFY(events.listen(hypr.filePath("events.sock")));

        Theme theme(dir.path(), nullptr, command, events.fullServerName());
        QTRY_VERIFY(events.hasPendingConnections());
        QLocalSocket *hyprland = events.nextPendingConnection();
        QTRY_COMPARE(lines(hypr.filePath("calls")), 2);
        QTRY_COMPARE(theme.radius(), 4);

        QVERIFY(write(hypr.filePath("response.json"), "{\"int\":10}"));
        QTest::qWait(300);
        QCOMPARE(lines(hypr.filePath("calls")), 2);
        hyprland->write("activewindow>>kitty,~\nconfigrel");
        hyprland->flush();
        QTest::qWait(100);
        QCOMPARE(lines(hypr.filePath("calls")), 2);
        hyprland->write("oaded>>\n");
        QTRY_COMPARE(theme.radius(), 10);
        QCOMPARE(lines(hypr.filePath("calls")), 3);
    }

    void themeReachesHyprlandOnceItListens() {
        QTemporaryDir dir, hypr;
        const QString command = fakeHyprctl(hypr.path());
        QVERIFY(write(hypr.filePath("response.json"), "{\"int\":4}"));
        Theme theme(dir.path(), nullptr, command, hypr.filePath("events.sock"));
        QTRY_COMPARE(theme.radius(), 4);

        QVERIFY(write(hypr.filePath("response.json"), "{\"int\":8}"));
        QLocalServer events;
        QVERIFY(events.listen(hypr.filePath("events.sock")));
        QTRY_VERIFY_WITH_TIMEOUT(events.hasPendingConnections(), 5000);
        QTRY_COMPARE(theme.radius(), 8);
    }

    void translatorFallsBackToEnglish() {
        QTemporaryDir dir;
        Translator translator(dir.path() + "/language", dir.path());
        QCOMPARE(translator.language(), QString("en"));
        QVERIFY(translator.translate("Main", "Save").isNull());
    }

    void translatorFollowsTheLanguageFile() {
        QTemporaryDir dir;
        QVERIFY(write(dir.path() + "/language", "pt-BR\n"));
        QVERIFY(write(dir.path() + "/pt.json", R"({"Save": "Guardar", "Open": "Abrir"})"));
        QVERIFY(write(dir.path() + "/pt-BR.json", R"({"Save": "Salvar"})"));

        Translator translator(dir.path() + "/language", dir.path());
        QCOMPARE(translator.language(), QString("pt-BR"));
        QCOMPARE(translator.translate("Main", "Save"), QString("Salvar"));
        QCOMPARE(translator.translate("Main", "Open"), QString("Abrir"));
        QVERIFY(translator.translate("Main", "Quit").isNull());
    }

    void translatorSeesAFirstPick() {
        QTemporaryDir dir;
        QVERIFY(write(dir.path() + "/da.json", R"({"Save": "Gem"})"));
        Translator translator(dir.path() + "/omarchy/language", dir.path());
        QVERIFY(QDir(dir.path()).mkpath("omarchy"));
        QVERIFY(write(dir.path() + "/omarchy/language", "da\n"));
        QTRY_COMPARE(translator.translate("Main", "Save"), QString("Gem"));
    }

    void translatorPicksPluralForms() {
        QTemporaryDir dir;
        QVERIFY(write(dir.path() + "/language", "ru\n"));
        QVERIFY(write(dir.path() + "/en.json", R"({"%n clips": {"one": "%n clip", "other": "%n clips"},
                                                   "%n files": {"one": "%n file", "other": "%n files"}})"));
        QVERIFY(write(dir.path() + "/ru.json", R"({"%n clips": {"one": "%n клип", "few": "%n клипа", "many": "%n клипов", "other": "%n клипа"}})"));

        Translator translator(dir.path() + "/language", dir.path());
        QCOMPARE(translator.translate("Main", "%n clips", nullptr, 21), QString("%n клип"));
        QCOMPARE(translator.translate("Main", "%n clips", nullptr, 22), QString("%n клипа"));
        QCOMPARE(translator.translate("Main", "%n clips", nullptr, 25), QString("%n клипов"));
        QCOMPARE(translator.translate("Main", "%n files", nullptr, 21), QString("%n files"));
    }

    void englishCatalogListsEveryString() {
        const QString sources = QFileInfo(QFINDTESTDATA("../src/Main.qml")).absolutePath();
        QStringList problems;
        const QMap<QString, bool> used = translatables(sources, &problems);
        const QJsonObject english = readCatalog(sources + "/i18n/en.json");
        for (auto it = used.begin(); it != used.end(); ++it) {
            const QJsonValue value = english.value(it.key());
            if (value.isUndefined())
                problems << "missing from en.json: " + it.key();
            else if (it.value() && (value.toObject().keys() != QStringList{"one", "other"}
                                    || value.toObject().value("other").toString() != it.key()))
                problems << "counted, so needs its one and other forms: " + it.key();
            else if (!it.value() && value.toString() != it.key())
                problems << "should be itself: " + it.key();
        }
        for (const QString &key : english.keys())
            if (!used.contains(key))
                problems << "in en.json but no source translates it: " + key;
        QVERIFY2(problems.isEmpty(), qPrintable(problems.join('\n')));
    }

    void catalogsMatchTheEnglishOne() {
        const QString folder = QFileInfo(QFINDTESTDATA("../src/i18n/en.json")).absolutePath();
        const QJsonObject english = readCatalog(folder + "/en.json");
        QStringList problems;
        for (const QFileInfo &file : QDir(folder).entryInfoList({"*.json"}, QDir::Files)) {
            const QString code = file.completeBaseName();
            const QJsonObject catalog = readCatalog(file.filePath());
            if (catalog.isEmpty())
                problems << code + ": not a JSON object, or empty";
            QSet<QString> categories{"other", Translator::pluralCategory(code, 1000000)};
            for (long long n = 0; n <= 1000; ++n)
                categories << Translator::pluralCategory(code, n);
            for (auto it = catalog.begin(); it != catalog.end(); ++it) {
                const QString where = code + ": " + it.key() + ": ";
                const QJsonValue source = english.value(it.key());
                if (source.isUndefined()) {
                    problems << where + "not in en.json";
                } else if (source.isString()) {
                    if (!it.value().isString() || it.value().toString().isEmpty())
                        problems << where + "needs a translation";
                    else if (placeholders(it.value().toString()) != placeholders(it.key()))
                        problems << where + "has other placeholders than the English";
                } else {
                    const QJsonObject forms = it.value().toObject();
                    const QStringList wanted = placeholders(source.toObject().value("other").toString());
                    for (const QString &category : categories)
                        if (forms.value(category).toString().isEmpty())
                            problems << where + "needs its " + category + " form";
                    for (auto form = forms.begin(); form != forms.end(); ++form) {
                        const QStringList has = placeholders(form.value().toString());
                        QStringList needed = wanted;
                        if (form.key() != "other")
                            needed.removeIf([&](const QString &p) { return p.endsWith('n') && !has.contains(p); });
                        if (has != needed)
                            problems << where + form.key() + " has other placeholders than the English";
                    }
                }
            }
        }
        QVERIFY2(problems.isEmpty(), qPrintable(problems.join('\n')));
    }

    void windowLoadsAndAnswersTheKeyboard() {
        QTemporaryDir dir, cfgDir, stateDir, dataDir;
        Translator translator(dir.path() + "/language");
        QCoreApplication::installTranslator(&translator);
        Theme theme(dir.path());
        const QString bundledSkins = QFINDTESTDATA("../assets/skins");
        QVERIFY(!bundledSkins.isEmpty());
        SkinManager skin(dir.path() + "/user-skins", bundledSkins);
        Backend backend(cfgDir.path());
        BezzController bezz(&backend, stateDir.path(), dataDir.path(), true, false);
        CastManager castManager(&backend, false);
        CreatorUploadManager uploader(&backend);
        // A pending row exposes all four actions. Never read the user's Vault.
        QTemporaryDir vaultRoot;
        QVERIFY(vaultRoot.isValid());
        QFile registry(vaultRoot.filePath("vault-registry.json"));
        QVERIFY(registry.open(QIODevice::WriteOnly));
        const QJsonObject pending{{"id", "pending-row"}, {"title", "Pending"},
                                  {"sha256", QString(64, QLatin1Char('a'))}, {"ocmeStatus", "not_uploaded"},
                                  {"filePath", vaultRoot.filePath("absent.dummy")}};
        registry.write(QJsonDocument(QJsonObject{{"videos", QJsonArray{pending}}}).toJson());
        registry.close();
        const QByteArray previousRoot = qgetenv("OMARCHY_VAULT_ROOT");
        qputenv("OMARCHY_VAULT_ROOT", vaultRoot.path().toUtf8());
        const auto restoreRoot = qScopeGuard([&] {
            if (previousRoot.isNull())
                qunsetenv("OMARCHY_VAULT_ROOT");
            else
                qputenv("OMARCHY_VAULT_ROOT", previousRoot);
        });
        LocalVaultManager vault(&backend);
        LinkedPlaylistManager linkedPlaylists(&backend, &vault, dir.filePath("linked"));
        bezz.setCastManager(&castManager);
        bezz.setSkinManager(&skin);
        DesktopWindowController desktopWin;

        // Verify pure desktop-anchored shell expansion geometry math (center, dragged, resized, edge-clamped).
        {
            const QRect mon(0, 32, 1512, 950);
            const QSize ctxSz = DesktopWindowController::computeContextualShellSize(QSize(960, 720), QSize(420, 236), mon);
            QCOMPARE(ctxSz, QSize(960, 720));
            // Dragged player at (500, 420) with local TV offset (140, 260) -> expanded window anchors at (360, 160)!
            const QRect exp = DesktopWindowController::computeExpandedWindowRect(QRect(500, 420, 420, 236), ctxSz, QPoint(140, 260), mon);
            QCOMPARE(exp, QRect(360, 160, 960, 720));
            // Dragged to top-left corner -> clamps cleanly inside monitor work area (never off-screen!).
            const QRect clamped = DesktopWindowController::computeExpandedWindowRect(QRect(20, 40, 420, 236), ctxSz, QPoint(140, 260), mon);
            QVERIFY(clamped.x() >= mon.x());
            QVERIFY(clamped.y() >= mon.y());
            QVERIFY(clamped.right() <= mon.right());
            QVERIFY(clamped.bottom() <= mon.bottom());
        }

        QQmlApplicationEngine engine;
        engine.addImportPath(QStringLiteral("qrc:/"));
        engine.addImportPath(QStringLiteral("qrc:/qt/qml"));
        QStringList warnings;
        connect(&engine, &QQmlEngine::warnings, this, [&](const QList<QQmlError> &errors) {
            for (const auto &error : errors)
                warnings << error.toString();
        });
        engine.rootContext()->setContextProperty("translator", &translator);
        engine.rootContext()->setContextProperty("theme", &theme);
        engine.rootContext()->setContextProperty("skin", &skin);
        engine.rootContext()->setContextProperty("backend", &backend);
        engine.rootContext()->setContextProperty("bezz", &bezz);
        engine.rootContext()->setContextProperty("castManager", &castManager);
        engine.rootContext()->setContextProperty("uploader", &uploader);
        engine.rootContext()->setContextProperty("vault", &vault);
        engine.rootContext()->setContextProperty("linkedPlaylists", &linkedPlaylists);
        engine.rootContext()->setContextProperty("desktopWin", &desktopWin);
        engine.load(QUrl("qrc:/Main.qml"));
        QVERIFY(!engine.rootObjects().isEmpty());
        auto *window = qobject_cast<QQuickWindow *>(engine.rootObjects().first());
        QVERIFY(window);
        QVERIFY(QTest::qWaitForWindowExposed(window));
        window->requestActivate();
        QVERIFY(QTest::qWaitForWindowActive(window));
        bezz.setTrustedUiWindow(window);

        auto *heroWatch = item(window->contentItem(), "heroWatchButton");
        QVERIFY(heroWatch);
        QCOMPARE(heroWatch->property("resolvedTextColor").value<QColor>(), theme.accentForeground());

        // Keep the decorative flag only where the idle hero has room for it.
        auto *flag = window->findChild<WavingFlag *>();
        auto *headline = window->findChild<QQuickItem *>("heroStageHeadline");
        auto *stageViewport = window->findChild<QQuickItem *>("videoViewport");
        auto *drawerSlot = window->findChild<QQuickItem *>("rightPanelSlot");
        QVERIFY(flag && headline && stageViewport && drawerSlot && skin.flagEnabled());
        window->resize(1280, 760);
        QTRY_VERIFY(flag->isVisible());
        QTRY_VERIFY(!flag->mapRectToScene(flag->boundingRect()).intersects(
            headline->mapRectToScene(headline->boundingRect())));

        window->resize(460, 380);
        QTRY_VERIFY2(!flag->isVisible(), "Flag covers the idle headline in a quarter tile");

        // The Channels tab strip must fit its actual dock, including the action column.
        QTest::keyClick(window, Qt::Key_G);
        QTRY_VERIFY(drawerSlot->isVisible() && drawerSlot->width() > 0
                    && qAbs(drawerSlot->width() - drawerSlot->property("activeTargetW").toReal()) < 0.5);
        const auto directoryFits = [&] {
            QList<QRectF> seen;
            for (const auto *name : {"channelDrawerPin", "channelDrawerClose", "channelTab-ocme",
                                     "channelTab-vault", "channelTab-playlists", "channelTab-community",
                                     "channelDirectoryRefresh", "channelDirectoryList"}) {
                auto *control = item(drawerSlot, QString::fromLatin1(name));
                if (!control || !control->isVisible())
                    return false;
                const auto bounds = control->mapRectToItem(drawerSlot, control->boundingRect());
                if (bounds.width() < 24 || bounds.height() < 24 || !drawerSlot->boundingRect().contains(bounds))
                    return false;
                for (const auto &other : seen) {
                    if (bounds.intersects(other))
                        return false;
                }
                seen.append(bounds);
            }
            return true;
        };
        QTRY_VERIFY2(directoryFits(), "Channel tabs, list and controls must fit the narrow drawer");
        auto clickTab = [&](QQuickItem *tab) {
            QTest::mouseClick(window, Qt::LeftButton, Qt::NoModifier,
                              tab->mapToScene(tab->boundingRect().center()).toPoint());
        };
        // Danish has wider status and playback labels than English.
        QFile language(dir.filePath("vault-language"));
        QVERIFY(language.open(QIODevice::WriteOnly));
        language.write("da\n");
        language.close();
        Translator danish(language.fileName());
        QVERIFY(QCoreApplication::installTranslator(&danish));
        engine.retranslate();
        QTRY_VERIFY(directoryFits());
        clickTab(item(drawerSlot, "channelTab-vault"));
        auto *vaultList = item(drawerSlot, "channelVaultList");
        auto *linkedToggle = item(drawerSlot, "channelLinkedToggle");
        QVERIFY(vaultList && linkedToggle);
        QTRY_VERIFY(vaultList->isVisible() && linkedToggle->isVisible());
        QTRY_VERIFY2(vaultList->height() >= 40, "Keep a usable Vault viewport below the channel tabs");
        QVERIFY(drawerSlot->boundingRect().contains(
            linkedToggle->mapRectToItem(drawerSlot, linkedToggle->boundingRect())));
        QTRY_COMPARE(vaultList->property("count").toInt(), 1);
        QVERIFY(QMetaObject::invokeMethod(vaultList, "positionViewAtEnd"));
        QTRY_VERIFY(item(vaultList, "vaultOcmeToggle"));
        auto *toggle = item(vaultList, "vaultOcmeToggle");
        QVERIFY(toggle->isVisible());
        QTRY_VERIFY2(vaultList->boundingRect().contains(
            toggle->mapRectToItem(vaultList, toggle->boundingRect())),
            "Keep the entire pending-row status toggle inside the scrolled Vault");
        auto *row = item(vaultList, "vaultVideoRow");
        QVERIFY(row && vaultList->boundingRect().contains(row->mapRectToItem(vaultList, row->boundingRect())));

        // At minimum size a seek bar and offline transfer error still leave one complete row.
        window->resize(440, 340);
        backend.updateMediaTimeline(12000, 90000, true);
        QVERIFY(!backend.enrolled() && !backend.hasCreatorSession());
        QVERIFY(!vault.pullFromCubi({}, {}) && !vault.shareVaultError().isEmpty());
        auto *dock = item(window->contentItem(), "bottomControlDock");
        auto *status = item(drawerSlot, "vaultTransferStatus");
        auto *panel = item(drawerSlot, "rightPanelContent");
        auto *tip = window->findChild<QObject *>("vaultTransferDetail");
        QVERIFY(dock && status && panel && tip);
        const auto contains = [](QQuickItem *outer, QQuickItem *inner) {
            return outer->boundingRect().contains(inner->mapRectToItem(outer, inner->boundingRect()));
        };
        QTRY_VERIFY(dock->height() == 78 && status->isVisible() && status->property("truncated").toBool());
        QTRY_VERIFY(vaultList->height() >= 44 && contains(drawerSlot, vaultList)
                    && contains(vaultList, row) && contains(vaultList, toggle) && contains(drawerSlot, status));

        // Tab reveals the clipped status. Its tooltip must leave wheel scrolling available.
        QTest::keyClick(window, Qt::Key_I);
        QTRY_VERIFY(panel->property("interactive").toBool() && !contains(drawerSlot, status));
        for (int i = 0; i < 60 && !status->hasActiveFocus(); ++i)
            QTest::keyClick(window, Qt::Key_Tab);
        QTRY_VERIFY(status->hasActiveFocus() && contains(drawerSlot, status) && tip->property("visible").toBool());
        const auto point = panel->mapToScene(QPointF(14, panel->height() - 16));
        QTest::mouseMove(window, point.toPoint());
        for (int i = 0; i < 14 && !panel->property("atYBeginning").toBool(); ++i) {
            QTest::wheelEvent(window, point, QPoint(0, 120));
            QTest::qWait(100);
        }
        QTRY_VERIFY(panel->property("atYBeginning").toBool() && !tip->property("visible").toBool());
        QTest::keyClick(window, Qt::Key_I);
        QTRY_VERIFY(!panel->property("interactive").toBool() && contains(drawerSlot, status));

        // Switch lists while telemetry is open. Use a display-only card, with no linked storage.
        auto *linked = item(drawerSlot, "channelLinkedList");
        const QVariantMap card{{"title", "Linked test"}, {"syncMode", "single_owner"},
                               {"localItems", 0}, {"totalItems", 2}, {"revision", 1}, {"epoch", 1}};
        QVERIFY(linked && linked->setProperty("model", QVariantList{card}));
        for (int i = 0; i < 60 && !linkedToggle->hasActiveFocus(); ++i)
            QTest::keyClick(window, Qt::Key_Tab);
        QTRY_VERIFY(linkedToggle->hasActiveFocus());
        QTest::keyClick(window, Qt::Key_I);
        QTRY_VERIFY(panel->property("interactive").toBool() && contains(drawerSlot, linkedToggle));

        // Return normally tunes the selected channel and closes the drawer in this state.
        QVERIFY(backend.totalChannelCount() > 0 && !backend.playbackRequested());
        QVERIFY(!window->property("typing").toBool() && !window->property("quickSwitcherOpen").toBool());
        QSignalSpy channelActions(&backend, &Backend::operatorManualAction);
        QTest::keyClick(window, Qt::Key_Return);
        QTRY_VERIFY(linked->isVisible() && !vaultList->isVisible());
        QTest::keyClick(window, Qt::Key_Enter, Qt::KeypadModifier);
        QTRY_VERIFY(vaultList->isVisible() && !linked->isVisible());
        QTest::keyClick(window, Qt::Key_Space);
        QTRY_VERIFY(linked->isVisible() && !vaultList->isVisible());
        QVERIFY(channelActions.isEmpty() && !backend.playbackRequested() && window->property("drawerOpen").toBool());
        QTRY_VERIFY(item(linked, "linkedPlaylistRow"));
        auto *linkedRow = item(linked, "linkedPlaylistRow");
        QTRY_VERIFY(linkedRow->height() >= 80);
        QTRY_VERIFY(contains(linked, linkedRow));

        // Use the panel margin outside the nested list after its layout has settled.
        const auto margin = panel->mapToScene(QPointF(6, panel->height() / 2));
        QTest::mouseMove(window, margin.toPoint());
        for (int i = 0; i < 14 && !panel->property("atYEnd").toBool(); ++i) {
            QTest::wheelEvent(window, margin, QPoint(0, -120));
            QTest::qWait(100);
        }
        QTRY_VERIFY(!panel->property("moving").toBool());
        QVERIFY(panel->property("atYEnd").toBool());
        QVERIFY(contains(linked, linkedRow));
        QVERIFY(contains(drawerSlot, linked));
        QVERIFY(contains(drawerSlot, linkedToggle));
        clickTab(linkedToggle);
        QTRY_VERIFY(vaultList->isVisible() && !linked->isVisible());
        QTRY_VERIFY(contains(drawerSlot, vaultList));
        QTest::keyClick(window, Qt::Key_I);
        QTRY_VERIFY(!panel->property("interactive").toBool());
        backend.updateMediaTimeline(0, 0, false);
        window->resize(460, 380);
        QTRY_VERIFY(dock->height() == 66);
        QVERIFY(linkedToggle->hasActiveFocus());
        clickTab(item(drawerSlot, "channelTab-ocme"));
        QTRY_VERIFY(directoryFits());
        QVERIFY(!linkedToggle->hasActiveFocus());
        QCoreApplication::removeTranslator(&danish);
        engine.retranslate();
        QTRY_VERIFY(directoryFits());
        QTest::keyClick(window, Qt::Key_Escape);
        QTRY_VERIFY(!window->property("drawerOpen").toBool());

        // Opening the guide reduces the stage even in a tall window.
        window->resize(460, 900);
        QTRY_VERIFY(stageViewport->width() == 460 && stageViewport->height() > 600 && flag->isVisible());
        QVERIFY(!window->property("drawerOpen").toBool());
        QTest::keyClick(window, Qt::Key_G);
        QTRY_VERIFY(window->property("drawerOpen").toBool());
        QTRY_VERIFY(drawerSlot->isVisible() && drawerSlot->width() == 460 && drawerSlot->height() > 0
                    && qAbs(drawerSlot->height() - drawerSlot->property("activeTargetH").toReal()) < 0.5
                    && stageViewport->height() < 460);
        QTRY_VERIFY2(directoryFits(), "Channel controls must fit after switching to a bottom drawer");
        QTRY_VERIFY2(!flag->isVisible(), "Flag covers the headline above the guide");
        QTest::keyClick(window, Qt::Key_Escape);
        QTRY_VERIFY(!window->property("drawerOpen").toBool());
        window->resize(1280, 760);
        QTRY_VERIFY2(flag->isVisible(), "Flag must return when space is available again");

        // Toggle Bezz Co-Drive Rail (J) and test local "What's live?" card generation!
        QVERIFY(!window->property("bezzOpen").toBool());
        QTest::keyClick(window, Qt::Key_J);
        QTRY_VERIFY(window->property("bezzOpen").toBool());
        bezz.sendMessage("What's live right now?");
        QVERIFY(bezz.chatEntries().size() >= 3);
        QTest::keyClick(window, Qt::Key_Escape);
        QTRY_VERIFY(!window->property("bezzOpen").toBool());

        // Toggle Stats for Nerds (I).
        QTest::keyClick(window, Qt::Key_I);
        QTRY_VERIFY(window->property("statsOpen").toBool());
        QTest::keyClick(window, Qt::Key_I);
        QTRY_VERIFY(!window->property("statsOpen").toBool());

        // Command palette (Ctrl+K), Settings (S), Shortcuts (?).
        auto *palette = window->findChild<QObject *>("commandPalette");
        QVERIFY(palette);
        QTest::keyClick(window, Qt::Key_K, Qt::ControlModifier);
        QTRY_VERIFY(palette->property("opened").toBool());
        QTest::keyClick(window, Qt::Key_Escape);
        QTRY_VERIFY(!palette->property("visible").toBool());

        auto *settings = window->findChild<QObject *>("settingsDialog");
        QVERIFY(settings);
        QTest::keyClick(window, Qt::Key_S);
        QTRY_VERIFY(settings->property("opened").toBool());
        QTest::keyClick(window, Qt::Key_Escape);
        QTRY_VERIFY(!settings->property("visible").toBool());

        auto *help = window->findChild<QObject *>("help");
        QVERIFY(help);
        QTest::keyClick(window, '?');
        QTRY_VERIFY(help->property("opened").toBool());
        QTest::keyClick(window, Qt::Key_Escape);
        QTRY_VERIFY(!help->property("visible").toBool());

        // Playlist Studio Editor & Share sheets open cleanly with zero QML warnings.
        const QString plId = backend.createPlaylist(QStringLiteral("Studio Test"), QStringLiteral("Demo"));
        QVERIFY(backend.openPlaylistEditor(plId));
        auto *editorSheet = window->findChild<QObject *>("playlistEditorSheet");
        QVERIFY(editorSheet);
        QMetaObject::invokeMethod(editorSheet, "open");
        QTRY_VERIFY(editorSheet->property("opened").toBool());
        QTest::keyClick(window, Qt::Key_Escape);
        QTRY_VERIFY(!editorSheet->property("visible").toBool());

        auto *shareSheet = window->findChild<QObject *>("sharePlaylistSheet");
        QVERIFY(shareSheet);
        QMetaObject::invokeMethod(shareSheet, "openForChannel", Q_ARG(QVariant, plId));
        QTRY_VERIFY(shareSheet->property("opened").toBool());
        QTest::keyClick(window, Qt::Key_Escape);
        QTRY_VERIFY(!shareSheet->property("visible").toBool());

        // Responsive Hyprland tiling & compact resize checks (560x420 quarter-tile).
        window->resize(560, 420);
        QTRY_COMPARE(window->width(), 560);
        QTRY_COMPARE(window->height(), 420);

        // Mutual drawer exclusion on narrow tiles: opening Bezz closes Guide cleanly.
        QTest::keyClick(window, Qt::Key_G);
        QTRY_VERIFY(window->property("drawerOpen").toBool());
        QTest::keyClick(window, Qt::Key_J);
        QTRY_VERIFY(window->property("bezzOpen").toBool());
        QTRY_VERIFY(!window->property("drawerOpen").toBool());
        QTest::keyClick(window, Qt::Key_Escape);
        QTRY_VERIFY(!window->property("bezzOpen").toBool());

        // Modal sheets clamp height cleanly inside short 420px tiles (zero off-screen clipping).
        QTest::keyClick(window, Qt::Key_S);
        QTRY_VERIFY(settings->property("opened").toBool());
        QVERIFY(settings->property("height").toDouble() <= window->height());
        QTest::keyClick(window, Qt::Key_Escape);
        QTRY_VERIFY(!settings->property("visible").toBool());

        QVERIFY(backend.openPlaylistEditor(plId));
        QMetaObject::invokeMethod(editorSheet, "open");
        QTRY_VERIFY(editorSheet->property("opened").toBool());
        QVERIFY(editorSheet->property("height").toDouble() <= window->height());
        QTest::keyClick(window, Qt::Key_Escape);
        QTRY_VERIFY(!editorSheet->property("visible").toBool());

        // Extreme quarter-tile resize check (460x380): drawers & modals must fit cleanly with zero clipping.
        window->resize(460, 380);
        QTRY_COMPARE(window->width(), 460);
        QTRY_COMPARE(window->height(), 380);

        auto *bezzRail = window->findChild<QQuickItem *>("bezzRail");
        QVERIFY(bezzRail);
        QTest::keyClick(window, Qt::Key_J);
        QTRY_VERIFY(window->property("bezzOpen").toBool());
        QTRY_VERIFY(bezzRail->isVisible() && bezzRail->width() >= 200);
        QVERIFY(bezzRail->width() <= window->width());
        auto *bezzCloseBtn = window->findChild<QQuickItem *>("bezzCloseBtn");
        auto *bezzSendBtn = window->findChild<QQuickItem *>("bezzSendBtn");
        QVERIFY(bezzCloseBtn && bezzSendBtn);
        QVERIFY2(bezzCloseBtn->mapToItem(bezzRail, QPointF(bezzCloseBtn->width(), 0)).x() <= bezzRail->width() + 1.0,
                 "Bezz close button overflows right edge of BezzRail");
        QVERIFY2(bezzSendBtn->mapToItem(bezzRail, QPointF(bezzSendBtn->width(), 0)).x() <= bezzRail->width() + 1.0,
                 "Bezz send button overflows right edge of BezzRail");
        auto *heroCol = window->findChild<QQuickItem *>("heroCol");
        auto *heroStageHeadline = window->findChild<QQuickItem *>("heroStageHeadline");
        QVERIFY(stageViewport && drawerSlot && heroCol && heroStageHeadline);
        QTRY_VERIFY2(drawerSlot->isVisible() && drawerSlot->width() >= 250.0
                         && stageViewport->width() <= 210.0,
                     "Stage viewport did not settle for open drawer at 460x380");
        QTRY_VERIFY2(heroCol->width() > 0.0 && heroCol->width() <= stageViewport->width() + 0.5,
                     "Hero column overflows stage viewport at 460x380 with drawer open");
        QTRY_VERIFY2(heroStageHeadline->property("paintedWidth").toDouble() > 0.0,
                     "Stage headline did not render at 460x380");
        QVERIFY2(heroStageHeadline->mapToItem(stageViewport, QPointF(0, 0)).x() >= -0.5,
                 "Stage headline clips left edge at 460x380 with drawer open");
        QVERIFY2(heroStageHeadline->mapToItem(stageViewport, QPointF(heroStageHeadline->width(), 0)).x()
                     <= stageViewport->width() + 0.5,
                 "Stage headline clips behind drawer at 460x380");
        QVERIFY2(heroStageHeadline->property("paintedWidth").toDouble() <= heroCol->width() + 1.0,
                 "Stage headline painted text overflows hero column at 460x380");
        QTest::keyClick(window, Qt::Key_Escape);
        QTRY_VERIFY(!window->property("bezzOpen").toBool());

        auto *consentSheet = window->findChild<QObject *>("bezzConsentSheet");
        QVERIFY(consentSheet);
        QMetaObject::invokeMethod(consentSheet, "open");
        QTRY_VERIFY(consentSheet->property("opened").toBool());
        QVERIFY(consentSheet->property("width").toDouble() <= window->width());
        QVERIFY(consentSheet->property("height").toDouble() <= window->height());
        QTest::keyClick(window, Qt::Key_Escape);
        QTRY_VERIFY(!consentSheet->property("visible").toBool());

        QMetaObject::invokeMethod(shareSheet, "openForChannel", Q_ARG(QVariant, plId));
        QTRY_VERIFY(shareSheet->property("opened").toBool());
        QVERIFY(shareSheet->property("width").toDouble() <= window->width());
        QVERIFY(shareSheet->property("height").toDouble() <= window->height());
        QTest::keyClick(window, Qt::Key_Escape);
        QTRY_VERIFY(!shareSheet->property("visible").toBool());

        auto *enrollSheet = window->findChild<QObject *>("enrollSheet");
        QVERIFY(enrollSheet);
        QMetaObject::invokeMethod(enrollSheet, "open");
        QTRY_VERIFY(enrollSheet->property("opened").toBool());
        QVERIFY(enrollSheet->property("width").toDouble() <= window->width());
        QVERIFY(enrollSheet->property("height").toDouble() <= window->height());
        QTest::keyClick(window, Qt::Key_Escape);
        QTRY_VERIFY(!enrollSheet->property("visible").toBool());

        // Multi-protocol Cast & QR sheet opens cleanly via C shortcut at extreme 460x380 tile.
        auto *castSheet = window->findChild<QObject *>("castSheet");
        QVERIFY(castSheet);
        QTest::keyClick(window, Qt::Key_C);
        QTRY_VERIFY(castSheet->property("opened").toBool());
        QVERIFY(castSheet->property("width").toDouble() <= window->width());
        QVERIFY(castSheet->property("height").toDouble() <= window->height());
        QTest::keyClick(window, Qt::Key_Escape);
        QTRY_VERIFY(!castSheet->property("visible").toBool());

        // Tall vertical split / mobile portrait check (460x900) + Fill/Fit (Z) + Zen Mode (X) + Launch Stage (H).
        window->resize(460, 900);
        QTRY_COMPARE(window->width(), 460);
        QTRY_COMPARE(window->height(), 900);
        QVERIFY(!backend.fillScreen());
        QTest::keyClick(window, Qt::Key_Z);
        QTRY_VERIFY(backend.fillScreen());
        QTest::keyClick(window, Qt::Key_Z);
        QTRY_VERIFY(!backend.fillScreen());

        // Living Launch Screen (default at startup) + Edge-to-Edge Cinema morph (H) + Minimal Mode (X) + Detached Compact PiP (P):
        QVERIFY(backend.tuneChannelById(plId));
        QTRY_VERIFY(backend.playbackRequested());
        QVERIFY(backend.homeMode());
        QVERIFY(!desktopWin.compactShell());
        QVERIFY(window->property("fullAppChromeActive").toBool());
        QVERIFY(!window->property("minimalMode").toBool());
        QVERIFY(window->property("ambientHomeActive").toBool());
        auto *lunarTv = window->findChild<QQuickItem *>("lunarVideoFrame");
        QVERIFY(lunarTv);
        QTRY_VERIFY(lunarTv->width() < window->width());

        // Verify zero-overlap v2.3.0 chrome views are present and playerBezel never overlays Full App Mode.
        auto *topChromeBar = window->findChild<QQuickItem *>("topChromeBar");
        auto *bottomControlDock = window->findChild<QQuickItem *>("bottomControlDock");
        auto *videoViewport = window->findChild<QQuickItem *>("videoViewport");
        auto *rightPanelSlot = window->findChild<QQuickItem *>("rightPanelSlot");
        auto *minimalStageOverlay = window->findChild<QQuickItem *>("minimalStageOverlay");
        QVERIFY(topChromeBar && bottomControlDock && videoViewport && rightPanelSlot && minimalStageOverlay);
        QVERIFY(topChromeBar->isVisible() && bottomControlDock->isVisible());
        QVERIFY(!minimalStageOverlay->isVisible());

        auto *playerBezel = window->findChild<QQuickItem *>("playerBezel");
        QVERIFY(playerBezel);
        QTRY_VERIFY(!playerBezel->isVisible());

        // Press H -> morphs to Edge-to-Edge Cinema inside videoViewport, press H again -> glides back to Living Launch Screen!
        QTest::keyClick(window, Qt::Key_H);
        QTRY_VERIFY(!window->property("ambientHomeActive").toBool());
        QTest::keyClick(window, Qt::Key_H);
        QTRY_VERIFY(window->property("ambientHomeActive").toBool());

        // Press X -> toggles Bare Minimal Player Mode smoothly inside window (without collapsing OS window to PiP)!
        QTest::keyClick(window, Qt::Key_X);
        QTRY_VERIFY(window->property("minimalMode").toBool());
        QVERIFY(!desktopWin.compactShell());
        QTRY_VERIFY(!window->property("fullAppChromeActive").toBool());
        QTRY_VERIFY(minimalStageOverlay->isVisible());
        QTRY_COMPARE(qRound(lunarTv->width()), window->width());
        QTRY_COMPARE(qRound(lunarTv->height()), window->height());
        QTest::keyClick(window, Qt::Key_X);
        QTRY_VERIFY(!window->property("minimalMode").toBool());
        QTRY_VERIFY(window->property("fullAppChromeActive").toBool());
        QTRY_VERIFY(!minimalStageOverlay->isVisible());
        QTRY_VERIFY(lunarTv->width() < window->width());

        // Press P -> collapses outer shell down to JUST the Detached Compact Floating PiP player!
        QTest::keyClick(window, Qt::Key_P);
        QTRY_VERIFY(desktopWin.compactShell());
        QTRY_VERIFY(playerBezel->isVisible());
        QTRY_COMPARE(qRound(lunarTv->width()), window->width());
        QTRY_VERIFY2(playerBezel->property("showPlayerControls").toBool(),
                     "Collapsing to Compact Floating Player must pulse controls visible on arrival");
        auto *restoreTopBtn = window->findChild<QQuickItem *>("playerCompactRestoreTopBtn");
        QVERIFY(restoreTopBtn);
        QTRY_VERIFY2(restoreTopBtn->isVisible(), "Restore button must be visible in Compact Floating Player");

        // Simulate idle hide then mouse movement inside Compact Floating Player -> controls MUST re-appear!
        playerBezel->setProperty("pointerInside", false);
        playerBezel->setProperty("compactMotionActive", false);
        const QPointF compactCenter = playerBezel->mapToScene(QPointF(playerBezel->width() * 0.5, playerBezel->height() * 0.5));
        QTest::mouseMove(window, compactCenter.toPoint() + QPoint(6, 4));
        QTRY_VERIFY2(playerBezel->property("showPlayerControls").toBool(),
                     "Moving mouse over Compact Floating Player must re-reveal player controls");

        // Opening Guide (G) while in Detached PiP MUST auto-expand the full app shell first.
        QTest::keyClick(window, Qt::Key_G);
        QTRY_VERIFY2(!desktopWin.compactShell(), "Opening Guide from Compact Shell must auto-expand app shell");
        QTRY_VERIFY(window->property("drawerOpen").toBool());
        QTest::keyClick(window, Qt::Key_Escape);
        QTRY_VERIFY(!window->property("drawerOpen").toBool());

        // Press P -> collapse again, then press P -> expands outer shell back around the floating player on Home!
        QTest::keyClick(window, Qt::Key_P);
        QTRY_VERIFY(desktopWin.compactShell());
        QTest::keyClick(window, Qt::Key_P);
        QTRY_VERIFY(!desktopWin.compactShell());
        QVERIFY(backend.homeMode());
        QVERIFY(backend.playbackRequested());
        QTRY_VERIFY(lunarTv->width() < window->width());

        // Narrow tiled-Bezz split (703x958 with Bezz open) docks inside rightPanelSlot with zero overlay on video!
        window->resize(703, 958);
        QTRY_COMPARE(window->width(), 703);
        QTRY_COMPARE(window->height(), 958);
        QTest::keyClick(window, Qt::Key_J);
        QTRY_VERIFY(window->property("bezzOpen").toBool());
        QTRY_VERIFY(rightPanelSlot->isVisible());
        QVERIFY(!playerBezel->isVisible());
        QTest::keyClick(window, Qt::Key_Escape);
        QTRY_VERIFY(!window->property("bezzOpen").toBool());

        // Stopping playback while collapsed in Compact Shell (P) MUST auto-expand cleanly.
        QTest::keyClick(window, Qt::Key_P);
        QTRY_VERIFY(desktopWin.compactShell());
        backend.stopPlayback();
        QTRY_VERIFY(!backend.playbackRequested());
        QTRY_VERIFY2(!desktopWin.compactShell(), "Stopping playback while minimized must auto-expand the shell");
        QVERIFY(backend.homeMode());

        // Phase 4C UI Gate 1: Agents & Trust inspector tab (daemon + mesh + signed card + grant mint/revoke).
        QVERIFY(bezz.agentCardSummary().value("manifestExists").toBool());
        QVERIFY(bezz.agentCardSummary().value("signatureVerified").toBool());
        QMetaObject::invokeMethod(consentSheet, "openOnTab", Q_ARG(QVariant, QStringLiteral("trust")));
        QTRY_VERIFY(consentSheet->property("opened").toBool());
        auto *agentsTrustSection = window->findChild<QQuickItem *>("agentsTrustSection");
        QVERIFY(agentsTrustSection);
        QTRY_VERIFY(agentsTrustSection->isVisible());
        QVERIFY(bezz.mintLocalRuntimeGrant(QStringLiteral("mcp.sock"), QStringLiteral("mcp:read"), QStringLiteral("T1"), QStringLiteral("ui-smoke")));
        QTRY_COMPARE(bezz.activeGrants().size(), 1);
        const QString uiGrantId = bezz.activeGrants().first().toMap().value("grant_id").toString();
        QVERIFY(bezz.revokeRuntimeGrant(uiGrantId));
        QTRY_COMPARE(bezz.activeGrants().size(), 0);
        QTest::keyClick(window, Qt::Key_Escape);
        QTRY_VERIFY(!consentSheet->property("visible").toBool());

        // Phase 4C UI Gate 2: InlineElicitation form submission cleanly resolves & dismisses.
        bezz.triggerInlineElicitation(
            QStringLiteral("form"),
            QStringLiteral("Curator Preferences"),
            QStringLiteral("Pick a target label"),
            QVariantMap{
                {QStringLiteral("requestedSchema"),
                 QVariantMap{
                     {QStringLiteral("type"), QStringLiteral("object")},
                     {QStringLiteral("properties"),
                      QVariantMap{{QStringLiteral("title"),
                                   QVariantMap{{QStringLiteral("type"), QStringLiteral("string")},
                                               {QStringLiteral("default"), QStringLiteral("Late Night Vinyl")}}}}},
                 }},
            });
        QTRY_VERIFY(bezz.hasPendingElicitation());
        auto *elicSheet = window->findChild<QQuickItem *>("inlineElicitationSheet");
        QVERIFY(elicSheet);
        QTRY_VERIFY(elicSheet->isVisible());
        const QString uiElicId = bezz.pendingElicitation().value("elicitationId").toString();
        QVERIFY(bezz.respondElicitation(uiElicId, QStringLiteral("accept"), QVariantMap{{QStringLiteral("title"), QStringLiteral("Vinyl")}}));
        QTRY_VERIFY(!bezz.hasPendingElicitation());

        // Phase 4C UI Gate 3: Non-spoofable ExceptionGateSheet enforces 400ms arming delay + refuses bare Enter + approves on Ctrl+Enter.
        QVERIFY(bezz.triggerExceptionGateForTool(QStringLiteral("bezz_remove_channel"),
                                                 QVariantMap{{QStringLiteral("channelId"), plId}},
                                                 QStringLiteral("Delete Studio Test")));
        QTRY_VERIFY(bezz.hasPendingExceptionGate());
        auto *gateSheet = window->findChild<QQuickItem *>("exceptionGateSheet");
        QVERIFY(gateSheet);
        QTRY_VERIFY(gateSheet->isVisible());
        QTRY_VERIFY(gateSheet->hasActiveFocus());
        // Wait for initial focus & verify bare Enter NEVER approves (even before or after arming).
        QTest::keyClick(window, Qt::Key_Return);
        QTRY_VERIFY(!gateSheet->property("bareEnterNotice").toString().isEmpty());
        QVERIFY(bezz.hasPendingExceptionGate());
        QVERIFY(backend.findSmartChannel(plId) != nullptr);
        QTRY_VERIFY2(gateSheet->property("armed").toBool(), "ExceptionGateSheet must arm after >= 400ms");
        QTest::keyClick(window, Qt::Key_Return);
        QVERIFY(bezz.hasPendingExceptionGate());
        QVERIFY(backend.findSmartChannel(plId) != nullptr);
        QTest::keyClick(window, Qt::Key_Return, Qt::ControlModifier);
        QTRY_VERIFY(!bezz.hasPendingExceptionGate());
        QTRY_VERIFY(backend.findSmartChannel(plId) == nullptr);

        QVERIFY2(warnings.isEmpty(), qPrintable(warnings.join('\n')));
        QCoreApplication::removeTranslator(&translator);
    }

    void fullAppZeroOverlapMinimalModeAndTopRightChannelSwitcher() {
        QTemporaryDir dir, cfgDir, stateDir, dataDir;
        Translator translator(dir.path() + "/language");
        QCoreApplication::installTranslator(&translator);
        Theme theme(dir.path());
        SkinManager skin(dir.path() + "/user-skins");

        // Seed 10 OCME channels (CH 01..CH 10) into the local directory cache before constructing Backend.
        QVERIFY(QDir(cfgDir.path()).mkpath(QStringLiteral("cache")));
        const QJsonArray ocmeArr{
            QJsonObject{
                {"id", "ch-01"}, {"name", "The AI Music and Video Channel"}, {"shortName", "AIMVC"},
                {"slug", "aimvc"}, {"channelNumber", 1}, {"sortOrder", 1}, {"directoryVisibility", "public"},
                {"url", "https://aimvc.example.invalid"}, {"publicOrigin", "https://aimvc.example.invalid"},
                {"branding", QJsonObject{{"accentColor", "#8b5cf6"}, {"shortName", "AIMVC"}}}
            },
            QJsonObject{
                {"id", "ch-02"}, {"name", "Action! Dirt, Surf, Snow"}, {"shortName", "Action!"},
                {"slug", "dirt-surf-snow"}, {"channelNumber", 2}, {"sortOrder", 2}, {"directoryVisibility", "public"},
                {"url", "https://dirtsurfsnow.example.invalid"}, {"publicOrigin", "https://dirtsurfsnow.example.invalid"},
                {"branding", QJsonObject{{"accentColor", "#ef4444"}, {"shortName", "Action!"}}}
            },
            QJsonObject{
                {"id", "ch-03"}, {"name", "The Live Well Channel"}, {"shortName", "LiveWell"},
                {"slug", "livewell-channel"}, {"channelNumber", 3}, {"sortOrder", 3}, {"directoryVisibility", "public"},
                {"url", "https://livewell.example.invalid"}, {"publicOrigin", "https://livewell.example.invalid"},
                {"branding", QJsonObject{{"accentColor", "#10b981"}, {"shortName", "LiveWell"}}}
            },
            QJsonObject{
                {"id", "ch-04"}, {"name", "The Sound Room"}, {"shortName", "Sound Room"},
                {"slug", "the-sound-room"}, {"channelNumber", 4}, {"sortOrder", 4}, {"directoryVisibility", "public"},
                {"url", "https://soundroom.example.invalid"}, {"publicOrigin", "https://soundroom.example.invalid"},
                {"branding", QJsonObject{{"accentColor", "#3b82f6"}, {"shortName", "Sound Room"}}}
            },
            QJsonObject{
                {"id", "ch-05"}, {"name", "The Deep Archive"}, {"shortName", "Deep Archive"},
                {"slug", "solunaria"}, {"channelNumber", 5}, {"sortOrder", 5}, {"directoryVisibility", "public"},
                {"url", "https://solunaria.example.invalid"}, {"publicOrigin", "https://solunaria.example.invalid"},
                {"branding", QJsonObject{{"accentColor", "#d4a84b"}, {"shortName", "Deep Archive"}}}
            },
            QJsonObject{
                {"id", "ch-06"}, {"name", "Desert Shack"}, {"shortName", "Desert Shack"},
                {"slug", "desert-shack"}, {"channelNumber", 6}, {"sortOrder", 6}, {"directoryVisibility", "public"},
                {"url", "https://desertshack.example.invalid"}, {"publicOrigin", "https://desertshack.example.invalid"},
                {"branding", QJsonObject{{"accentColor", "#f59e0b"}, {"shortName", "Desert Shack"}}}
            },
            QJsonObject{
                {"id", "ch-07"}, {"name", "E/ACC TV"}, {"shortName", "E/ACC TV"},
                {"slug", "eacc-tv"}, {"channelNumber", 7}, {"sortOrder", 7}, {"directoryVisibility", "public"},
                {"url", "https://eacc.example.invalid"}, {"publicOrigin", "https://eacc.example.invalid"},
                {"branding", QJsonObject{{"accentColor", "#14b8a6"}, {"shortName", "E/ACC TV"}}}
            },
            QJsonObject{
                {"id", "ch-08"}, {"name", "Ensenada Beach"}, {"shortName", "Ensenada"},
                {"slug", "ensenada-beach"}, {"channelNumber", 8}, {"sortOrder", 8}, {"directoryVisibility", "public"},
                {"url", "https://ensenada.example.invalid"}, {"publicOrigin", "https://ensenada.example.invalid"},
                {"branding", QJsonObject{{"accentColor", "#ec4899"}, {"shortName", "Ensenada"}}}
            },
            QJsonObject{
                {"id", "ch-09"}, {"name", "Broadcast Cubi Showcase"}, {"shortName", "Cubi"},
                {"slug", "broadcastcubi-showcase"}, {"channelNumber", 9}, {"sortOrder", 9}, {"directoryVisibility", "coming_soon"},
                {"url", "https://cubi.example.invalid"}, {"publicOrigin", "https://cubi.example.invalid"},
                {"branding", QJsonObject{{"accentColor", "#a855f7"}, {"shortName", "Cubi"}}}
            },
            QJsonObject{
                {"id", "ch-10"}, {"name", "Channel 10 Cybernetic Lab"}, {"shortName", "CH 10"},
                {"slug", "cybernetic-lab"}, {"channelNumber", 10}, {"sortOrder", 10}, {"directoryVisibility", "public"},
                {"url", "https://cybernetic.example.invalid"}, {"publicOrigin", "https://cybernetic.example.invalid"},
                {"branding", QJsonObject{{"accentColor", "#39ff88"}, {"shortName", "CH 10"}}}
            }
        };
        const QByteArray ocmeCacheJson = QJsonDocument(QJsonObject{
            {"version", 1},
            {"endpoint", "https://ocmeregistry.com/api/public/channels?includeComingSoon=1"},
            {"etag", "W/\"test-10\""},
            {"channels", ocmeArr}
        }).toJson(QJsonDocument::Compact);
        QVERIFY(write(cfgDir.filePath("cache/ocme-directory.json"), ocmeCacheJson));

        Backend backend(cfgDir.path());
        QCOMPARE(backend.ocmeChannels().size(), 10);

        const QString sampleMp4 = QFileInfo(QFINDTESTDATA("../assets/preroll/bezz-booth-decks.mp4")).canonicalFilePath();
        QVERIFY(!sampleMp4.isEmpty());
        backend.connectors()->setLocalMediaDir(QFileInfo(sampleMp4).absolutePath());
        backend.connectors()->setLocalMediaEnabled(true);
        SmartChannel sampleCh;
        sampleCh.title = QStringLiteral("Omarchy Live Sample");
        sampleCh.query = QStringLiteral("studio");
        MediaItem sampleItem;
        sampleItem.id = QStringLiteral("sample-booth-decks");
        sampleItem.connector = QStringLiteral("local");
        sampleItem.title = QStringLiteral("Booth Decks");
        sampleItem.creator = QStringLiteral("Bezz Studio");
        sampleItem.sourceUri = QUrl::fromLocalFile(sampleMp4).toString();
        sampleItem.playableUrl = sampleItem.sourceUri;
        sampleCh.items = {sampleItem};
        const QString plId = backend.saveSmartChannel(sampleCh);
        QVERIFY(!plId.isEmpty());

        BezzController bezz(&backend, stateDir.path(), dataDir.path(), true, false);
        CastManager castManager(&backend, false);
        CreatorUploadManager uploader(&backend);
        LocalVaultManager vault(&backend);
        bezz.setCastManager(&castManager);
        bezz.setSkinManager(&skin);
        DesktopWindowController desktopWin;

        QQmlApplicationEngine engine;
        engine.addImportPath(QStringLiteral("qrc:/"));
        engine.addImportPath(QStringLiteral("qrc:/qt/qml"));
        QStringList warnings;
        connect(&engine, &QQmlEngine::warnings, this, [&](const QList<QQmlError> &errors) {
            for (const auto &error : errors)
                warnings << error.toString();
        });
        engine.rootContext()->setContextProperty("translator", &translator);
        engine.rootContext()->setContextProperty("theme", &theme);
        engine.rootContext()->setContextProperty("skin", &skin);
        engine.rootContext()->setContextProperty("backend", &backend);
        engine.rootContext()->setContextProperty("bezz", &bezz);
        engine.rootContext()->setContextProperty("castManager", &castManager);
        engine.rootContext()->setContextProperty("uploader", &uploader);
        engine.rootContext()->setContextProperty("vault", &vault);
        engine.rootContext()->setContextProperty("desktopWin", &desktopWin);
        engine.load(QUrl("qrc:/Main.qml"));
        QVERIFY(!engine.rootObjects().isEmpty());
        auto *window = qobject_cast<QQuickWindow *>(engine.rootObjects().first());
        QVERIFY(window);
        QVERIFY(QTest::qWaitForWindowExposed(window));
        window->requestActivate();
        QVERIFY(QTest::qWaitForWindowActive(window));
        bezz.setTrustedUiWindow(window);

        auto *tokensObj = engine.singletonInstance<QObject *>("OmarchyUI", "Tokens");
        QVERIFY(tokensObj);
        QCOMPARE(tokensObj->property("chromeTransitionMs").toInt(), 240);
        QCOMPARE(tokensObj->property("hudFadeMs").toInt(), 220);
        QCOMPARE(tokensObj->property("channelDwellMs").toInt(), 950);
        QCOMPARE(tokensObj->property("switcherExitGraceMs").toInt(), 260);
        QCOMPARE(tokensObj->property("minimalIdleHideMs").toInt(), 2400);

        auto *topChromeBar = window->findChild<QQuickItem *>("topChromeBar");
        auto *bottomControlDock = window->findChild<QQuickItem *>("bottomControlDock");
        auto *videoViewport = window->findChild<QQuickItem *>("videoViewport");
        auto *rightPanelSlot = window->findChild<QQuickItem *>("rightPanelSlot");
        auto *rightStatsPanel = window->findChild<QQuickItem *>("rightStatsPanel");
        auto *lunarVideoFrame = window->findChild<QQuickItem *>("lunarVideoFrame");
        auto *stageVideoOutput = window->findChild<QQuickItem *>("stageVideoOutput");
        auto *playerBezel = window->findChild<QQuickItem *>("playerBezel");
        auto *minimalStageOverlay = window->findChild<QQuickItem *>("minimalStageOverlay");
        auto *minimalPlayerToggleBtn = window->findChild<QQuickItem *>("minimalPlayerToggleBtn");
        QVERIFY(topChromeBar && bottomControlDock && videoViewport && rightPanelSlot && rightStatsPanel
                && lunarVideoFrame && playerBezel && minimalStageOverlay && minimalPlayerToggleBtn);

        const QString dumpDir = qEnvironmentVariable("OMARCHY_DUMP_SCREENSHOTS_DIR");
        auto dumpShot = [&](const QString &name) {
            if (dumpDir.isEmpty())
                return;
            QDir().mkpath(dumpDir);
            QTest::qWait(80);
            const QImage img = window->grabWindow();
            QVERIFY2(!img.isNull(), qPrintable("Null grabWindow for " + name));
            QVERIFY2(img.save(dumpDir + "/" + name), qPrintable("Failed saving screenshot " + name));
        };

        // Screenshot 1: Full App Mode Launch Stage (idle)
        dumpShot(QStringLiteral("01-full-app-home.png"));

        // Disable animations during rapid multi-size sweep BEFORE starting playback
        tokensObj->setProperty("reducedMotion", true);

        // Start real local playback so stageVideoOutput renders live frames
        QVERIFY(backend.tuneChannelById(plId));
        QTRY_VERIFY_WITH_TIMEOUT(backend.playing(), 5000);
        stageVideoOutput = window->findChild<QQuickItem *>("stageVideoOutput");
        QVERIFY(stageVideoOutput);

        auto itemRectInScene = [](QQuickItem *it) -> QRectF {
            return it->mapRectToScene(QRectF(0.0, 0.0, it->width(), it->height()));
        };
        auto assertNoOverlap = [&](QQuickItem *a, QQuickItem *b, const QString &ctx) {
            if (!a || !b || !a->isVisible() || !b->isVisible()
                || a->width() <= 0.5 || a->height() <= 0.5 || b->width() <= 0.5 || b->height() <= 0.5) {
                return;
            }
            const QRectF ra = itemRectInScene(a);
            const QRectF rb = itemRectInScene(b);
            const QRectF inter = ra.intersected(rb);
            QVERIFY2(inter.width() <= 0.5 || inter.height() <= 0.5,
                     qPrintable(QStringLiteral("%1: %2 (%3,%4 %5x%6) overlaps %7 (%8,%9 %10x%11) by %12x%13")
                                    .arg(ctx, a->objectName())
                                    .arg(ra.x()).arg(ra.y()).arg(ra.width()).arg(ra.height())
                                    .arg(b->objectName())
                                    .arg(rb.x()).arg(rb.y()).arg(rb.width()).arg(rb.height())
                                    .arg(inter.width()).arg(inter.height())));
        };
        auto assertInsideWindow = [&](QQuickItem *it, const QString &ctx) {
            if (!it || !it->isVisible() || it->width() <= 0.5 || it->height() <= 0.5)
                return;
            const QRectF r = itemRectInScene(it);
            QVERIFY2(r.left() >= -0.5 && r.top() >= -0.5
                         && r.right() <= window->width() + 0.5
                         && r.bottom() <= window->height() + 0.5,
                     qPrintable(QStringLiteral("%1: %2 (%3,%4 %5x%6) overflows %7x%8")
                                    .arg(ctx, it->objectName())
                                    .arg(r.x()).arg(r.y()).arg(r.width()).arg(r.height())
                                    .arg(window->width()).arg(window->height())));
        };

        auto verifyFullAppZeroOverlap = [&](const QString &ctx) {
            QVERIFY(!playerBezel->isVisible());
            QVERIFY(!minimalStageOverlay->isVisible());
            auto *quickList = window->findChild<QQuickItem *>("topRightChannelList");
            const QList<QQuickItem *> videos{videoViewport, lunarVideoFrame, stageVideoOutput};
            const QList<QQuickItem *> chromes{topChromeBar, bottomControlDock, rightPanelSlot, rightStatsPanel, quickList};
            for (QQuickItem *v : videos)
                assertInsideWindow(v, ctx);
            for (QQuickItem *c : chromes)
                assertInsideWindow(c, ctx);
            for (QQuickItem *v : videos) {
                for (QQuickItem *c : chromes)
                    assertNoOverlap(v, c, ctx);
            }
        };

        // 1. Mathematical zero-overlap sweep across all 6 geometries & 4 panel states (both Launch Stage & Cinema)
        const QList<QSize> sizes{
            {1280, 760}, {1024, 768}, {703, 958}, {560, 420}, {460, 380}, {460, 900}
        };
        for (const QSize &sz : sizes) {
            const bool portraitStack = (sz.width() < 600 && sz.height() > sz.width() * 1.15);
            window->resize(sz);
            QTRY_COMPARE(window->width(), sz.width());
            QTRY_COMPARE(window->height(), sz.height());
            QTRY_COMPARE(qRound(topChromeBar->width()), sz.width());
            QTRY_COMPARE(qRound(bottomControlDock->width()), sz.width());
            for (const bool homeView : {true, false}) {
                window->setProperty("ambientHomeActive", homeView);
                const QString prefix = QStringLiteral("%1x%2[%3]")
                                           .arg(sz.width()).arg(sz.height())
                                           .arg(homeView ? "home" : "cinema");

                auto waitClosedGeometry = [&]() {
                    QTRY_COMPARE(qRound(rightPanelSlot->isVisible() ? rightPanelSlot->width() : 0.0), 0);
                    QTRY_COMPARE(qRound(videoViewport->width()), sz.width());
                    QTRY_COMPARE(qRound(videoViewport->height()),
                                 sz.height() - qRound(topChromeBar->height()) - qRound(bottomControlDock->height()));
                    if (!homeView) {
                        QTRY_COMPARE(qRound(lunarVideoFrame->width()), sz.width());
                        QTRY_COMPARE(qRound(lunarVideoFrame->height()), qRound(videoViewport->height()));
                    } else {
                        QTRY_VERIFY(lunarVideoFrame->width() <= videoViewport->width() + 0.5
                                    && lunarVideoFrame->height() <= videoViewport->height() + 0.5);
                    }
                };
                auto waitPanelGeometry = [&]() {
                    if (portraitStack) {
                        QTRY_VERIFY(rightPanelSlot->isVisible() && rightPanelSlot->height() > 80);
                        QTRY_COMPARE(qRound(videoViewport->width()), sz.width());
                        QTRY_COMPARE(qRound(videoViewport->height()),
                                     sz.height() - qRound(topChromeBar->height())
                                         - qRound(bottomControlDock->height()) - qRound(rightPanelSlot->height()));
                    } else {
                        QTRY_VERIFY(rightPanelSlot->isVisible() && rightPanelSlot->width() >= 210);
                        QTRY_COMPARE(qRound(videoViewport->width()), sz.width() - qRound(rightPanelSlot->width()));
                        QTRY_COMPARE(qRound(videoViewport->height()),
                                     sz.height() - qRound(topChromeBar->height()) - qRound(bottomControlDock->height()));
                    }
                    if (!homeView) {
                        QTRY_COMPARE(qRound(lunarVideoFrame->width()), qRound(videoViewport->width()));
                        QTRY_COMPARE(qRound(lunarVideoFrame->height()), qRound(videoViewport->height()));
                    }
                };

                // (a) All panels closed
                window->setProperty("rightDrawerOpen", false);
                window->setProperty("fullAppQuickZapOpen", false);
                window->setProperty("statsOpen", false);
                waitClosedGeometry();
                verifyFullAppZeroOverlap(prefix + "-closed");

                // (b) Drawer open (G)
                QTest::keyClick(window, Qt::Key_G);
                QTRY_VERIFY(window->property("drawerOpen").toBool());
                waitPanelGeometry();
                verifyFullAppZeroOverlap(prefix + "-drawer");
                QTest::keyClick(window, Qt::Key_Escape);
                QTRY_VERIFY(!window->property("drawerOpen").toBool());
                waitClosedGeometry();

                // (c) Stats open (I)
                QTest::keyClick(window, Qt::Key_I);
                QTRY_VERIFY(window->property("statsOpen").toBool());
                QTRY_VERIFY(rightStatsPanel->isVisible() && rightStatsPanel->height() > 60);
                waitPanelGeometry();
                verifyFullAppZeroOverlap(prefix + "-stats");
                QTest::keyClick(window, Qt::Key_I);
                QTRY_VERIFY(!window->property("statsOpen").toBool());
                waitClosedGeometry();

                // (d) Top-Right Quick Channel Switcher open
                auto *trigger = window->findChild<QQuickItem *>("topRightChannelTrigger");
                QVERIFY(trigger);
                QTRY_VERIFY(trigger->isVisible() && trigger->width() > 20);
                QTest::mouseClick(window, Qt::LeftButton, Qt::NoModifier,
                                  trigger->mapToScene(QPointF(trigger->width() * 0.5, trigger->height() * 0.5)).toPoint());
                QTRY_VERIFY(window->property("fullAppQuickZapOpen").toBool());
                auto *list = window->findChild<QQuickItem *>("topRightChannelList");
                QVERIFY(list);
                QTRY_VERIFY(list->isVisible());
                waitPanelGeometry();
                QTRY_VERIFY(list->width() <= rightPanelSlot->width() + 0.5);
                verifyFullAppZeroOverlap(prefix + "-quickzap");
                QTest::keyClick(window, Qt::Key_Escape);
                QTRY_VERIFY(!window->property("fullAppQuickZapOpen").toBool());
                waitClosedGeometry();
            }
        }
        tokensObj->setProperty("reducedMotion", false);

        // Return to 1280x760 for real-time animated UX & screenshot checks
        window->resize(1280, 760);
        QTRY_COMPARE(window->width(), 1280);
        QTRY_COMPARE(window->height(), 760);
        QTRY_COMPARE(qRound(topChromeBar->width()), 1280);
        QTRY_COMPARE(qRound(bottomControlDock->width()), 1280);
        window->setProperty("ambientHomeActive", false);
        QTRY_COMPARE(qRound(lunarVideoFrame->width()), 1280);
        QTRY_COMPARE(qRound(lunarVideoFrame->height()), qRound(videoViewport->height()));

        // Screenshot 2: Full App Mode Cinema + Right Drawer open
        QTest::keyClick(window, Qt::Key_G);
        QTRY_VERIFY(window->property("drawerOpen").toBool());
        QTRY_COMPARE(qRound(rightPanelSlot->width()), 372);
        QTRY_COMPARE(qRound(lunarVideoFrame->width()), 1280 - 372);
        dumpShot(QStringLiteral("02-full-app-cinema-drawer.png"));
        QTest::keyClick(window, Qt::Key_Escape);
        QTRY_VERIFY(!window->property("drawerOpen").toBool());
        QTRY_COMPARE(qRound(rightPanelSlot->width()), 0);
        QTRY_COMPARE(qRound(lunarVideoFrame->width()), 1280);

        // Screenshot 3: Full App Mode Top-Right 10-Channel Switcher docked in right rail
        auto *fullTrigger = window->findChild<QQuickItem *>("topRightChannelTrigger");
        QVERIFY(fullTrigger);
        QTest::mouseClick(window, Qt::LeftButton, Qt::NoModifier,
                          fullTrigger->mapToScene(QPointF(fullTrigger->width() * 0.5, fullTrigger->height() * 0.5)).toPoint());
        QTRY_VERIFY(window->property("fullAppQuickZapOpen").toBool());
        QTRY_COMPARE(qRound(rightPanelSlot->width()), 276);
        QTRY_COMPARE(qRound(lunarVideoFrame->width()), 1280 - 276);
        auto *fullList = window->findChild<QQuickItem *>("topRightChannelList");
        QVERIFY(fullList && fullList->isVisible());
        dumpShot(QStringLiteral("03-full-app-quickzap.png"));
        QTest::keyClick(window, Qt::Key_Escape);
        QTRY_VERIFY(!window->property("fullAppQuickZapOpen").toBool());
        QTRY_COMPARE(qRound(rightPanelSlot->width()), 0);

        // 2. Smooth X toggle via minimalPlayerToggleBtn (with remembered drawer open)
        QTest::keyClick(window, Qt::Key_G);
        QTRY_VERIFY(window->property("drawerOpen").toBool());
        QTRY_VERIFY(qRound(rightPanelSlot->width()) >= 370);

        QTest::mouseClick(window, Qt::LeftButton, Qt::NoModifier,
                          minimalPlayerToggleBtn->mapToScene(
                              QPointF(minimalPlayerToggleBtn->width() * 0.5,
                                      minimalPlayerToggleBtn->height() * 0.5)).toPoint());
        QTRY_VERIFY(window->property("minimalMode").toBool());
        QTRY_VERIFY(!window->property("fullAppChromeActive").toBool());
        QTRY_COMPARE(qRound(topChromeBar->height()), 0);
        QTRY_COMPARE(qRound(bottomControlDock->height()), 0);
        QTRY_COMPARE(qRound(rightPanelSlot->width()), 0);
        QTRY_VERIFY(!topChromeBar->isVisible() && !bottomControlDock->isVisible() && !rightPanelSlot->isVisible());
        QTRY_COMPARE(qRound(videoViewport->width()), 1280);
        QTRY_COMPARE(qRound(videoViewport->height()), 760);
        QTRY_COMPARE(qRound(lunarVideoFrame->width()), 1280);
        QTRY_COMPARE(qRound(lunarVideoFrame->height()), 760);
        QVERIFY(minimalStageOverlay->isVisible());

        // 3. Minimal Mode idle cursor hiding (Qt::BlankCursor after 2400ms) + mouse-move wake (Qt::ArrowCursor)
        QTest::mouseMove(window, QPoint(640, 380));
        auto *whisperPill = window->findChild<QQuickItem *>("minimalWhisperPill");
        auto *minimalTrigger = window->findChild<QQuickItem *>("topRightChannelTrigger");
        auto *minimalExpandBtn = window->findChild<QQuickItem *>("minimalExpandBtn");
        QVERIFY(whisperPill && minimalTrigger && minimalExpandBtn);

        QTRY_COMPARE_WITH_TIMEOUT(window->cursor().shape(), Qt::BlankCursor, 5000);
        QTRY_VERIFY(!whisperPill->isVisible());
        QTRY_VERIFY(!minimalTrigger->isVisible());

        // Screenshot 4: Bare Minimal Mode idle pure stream
        dumpShot(QStringLiteral("04-minimal-idle.png"));

        // Pointer movement >= 2.0px wakes MinimalStageOverlay + cursor immediately
        QTest::mouseMove(window, QPoint(664, 398));
        QTRY_COMPARE(window->cursor().shape(), Qt::ArrowCursor);
        QTRY_VERIFY(whisperPill->isVisible() && whisperPill->opacity() >= 0.98);
        QTRY_VERIFY(minimalTrigger->isVisible() && minimalTrigger->parentItem()->opacity() >= 0.98);

        // Clicking channel label area on minimalWhisperPill must NOT leak through to toggle play/pause
        QVERIFY(backend.playing());
        const QPoint whisperLabelPt = whisperPill->mapToScene(
            QPointF(whisperPill->width() * 0.78, whisperPill->height() * 0.5)).toPoint();
        QTest::mouseClick(window, Qt::LeftButton, Qt::NoModifier, whisperLabelPt);
        QTest::qWait(80);
        QVERIFY2(backend.playing(), "Clicking whisper pill label must not leak through to stageMouse play/pause");

        // 4. Top-Right Quick Channel Switcher in Minimal Mode:
        //    (a) Hover-dwell (~950ms) advances dwellProgress and auto-opens without clicking
        const QPoint minTriggerPt = minimalTrigger->mapToScene(
            QPointF(minimalTrigger->width() * 0.5, minimalTrigger->height() * 0.5)).toPoint();
        QTest::mouseMove(window, minTriggerPt);
        QTest::mouseMove(window, minTriggerPt + QPoint(2, 1));
        QTRY_VERIFY_WITH_TIMEOUT(minimalTrigger->property("dwellProgress").toDouble() > 0.05, 1500);
        auto *minimalList = window->findChild<QQuickItem *>("topRightChannelList");
        QVERIFY(minimalList);
        QTRY_VERIFY_WITH_TIMEOUT(minimalList->isVisible() && minimalList->opacity() >= 0.98, 2200);

        // Screenshot 5: Bare Minimal Mode with Top-Right 10-Channel Switcher open
        dumpShot(QStringLiteral("05-minimal-channel-menu.png"));

        //    (b) Key_Down + Key_Return tunes the highlighted OCME channel and closes menu
        QTest::keyClick(window, Qt::Key_Down);
        QTest::keyClick(window, Qt::Key_Return);
        QTRY_COMPARE(backend.currentDisplayNumber(), QStringLiteral("CH 02"));
        QTRY_VERIFY(!minimalList->isVisible());

        //    (c) Hover-dwell auto-open again -> mouse-exit auto-dismisses after ~260ms
        QTest::mouseMove(window, QPoint(640, 380));
        QTRY_VERIFY(qFuzzyIsNull(minimalTrigger->property("dwellProgress").toDouble()));
        QTest::mouseMove(window, minTriggerPt);
        QTest::mouseMove(window, minTriggerPt + QPoint(2, 1));
        QTRY_VERIFY_WITH_TIMEOUT(minimalList->isVisible(), 2200);
        QTest::mouseMove(window, QPoint(100, 100));
        QTRY_VERIFY_WITH_TIMEOUT(!minimalList->isVisible(), 1500);

        //    (d) Click opens 10 OCME channels immediately and switches to CH 10
        std::function<QQuickItem *(QQuickItem *, const QString &)> findVisualChild =
            [&](QQuickItem *parentItem, const QString &name) -> QQuickItem * {
            if (!parentItem)
                return nullptr;
            if (parentItem->objectName() == name)
                return parentItem;
            for (QQuickItem *child : parentItem->childItems()) {
                if (auto *found = findVisualChild(child, name))
                    return found;
            }
            return nullptr;
        };
        QTest::mouseClick(window, Qt::LeftButton, Qt::NoModifier, minTriggerPt);
        QTRY_VERIFY(minimalList->isVisible() && minimalList->opacity() >= 0.98);
        QQuickItem *ch10Item = nullptr;
        QTRY_VERIFY((ch10Item = findVisualChild(minimalList, QStringLiteral("ocmeQuickChannel_10"))) != nullptr);
        QTRY_VERIFY(ch10Item->isVisible() && ch10Item->height() > 10);
        QTest::mouseClick(window, Qt::LeftButton, Qt::NoModifier,
                          ch10Item->mapToScene(QPointF(ch10Item->width() * 0.5, ch10Item->height() * 0.5)).toPoint());
        QTRY_COMPARE(backend.currentDisplayNumber(), QStringLiteral("CH 10"));
        QTRY_VERIFY(!minimalList->isVisible());

        //    (e) Esc closes TopRightChannelMenu BEFORE exiting Minimal Mode
        QTest::mouseClick(window, Qt::LeftButton, Qt::NoModifier, minTriggerPt);
        QTRY_VERIFY(minimalList->isVisible() && minimalList->opacity() >= 0.98);
        QTest::keyClick(window, Qt::Key_Escape);
        QTRY_VERIFY(!minimalList->isVisible());
        QVERIFY(window->property("minimalMode").toBool());

        //    (f) Clicking minimalExpandBtn restores Full App Mode AND remembered drawer!
        QTest::mouseMove(window, QPoint(640, 380));
        QTRY_VERIFY(minimalExpandBtn->isVisible());
        QTest::mouseClick(window, Qt::LeftButton, Qt::NoModifier,
                          minimalExpandBtn->mapToScene(
                              QPointF(minimalExpandBtn->width() * 0.5, minimalExpandBtn->height() * 0.5)).toPoint());
        QTRY_VERIFY(!window->property("minimalMode").toBool());
        QTRY_VERIFY(window->property("fullAppChromeActive").toBool());
        QTRY_VERIFY(window->property("drawerOpen").toBool());
        QCOMPARE(window->property("rightDrawerTab").toString(), QStringLiteral("channels"));
        QTRY_COMPARE(qRound(topChromeBar->height()), 48);
        QTRY_COMPARE(qRound(bottomControlDock->height()), 66);
        QTRY_VERIFY(qRound(rightPanelSlot->width()) >= 370);

        // Close restored drawer before verifying Full App ToastOverlay & hover-dwell switcher
        QTest::keyClick(window, Qt::Key_Escape);
        QTRY_VERIFY(!window->property("drawerOpen").toBool());
        QTRY_COMPARE(qRound(rightPanelSlot->width()), 0);

        // 5. ToastOverlay zero-overlap in Full App Mode (stays strictly inside topChromeBar even under zoom)
        auto sceneRect = [&](QQuickItem *it) -> QRectF {
            return itemRectInScene(it);
        };
        auto rectsOverlap = [](const QRectF &a, const QRectF &b) -> bool {
            const QRectF inter = a.intersected(b);
            return inter.width() > 0.0 && inter.height() > 0.0;
        };
        auto *toastOverlay = window->findChild<QQuickItem *>("toastOverlay");
        QVERIFY(toastOverlay);
        backend.showToast(QStringLiteral("Zero-overlap Full App Toast Check"), QStringLiteral("info"));
        QTRY_VERIFY(toastOverlay->isVisible() && toastOverlay->opacity() >= 0.98);
        QVERIFY(toastOverlay->height() <= 38.0);
        QVERIFY(sceneRect(toastOverlay).bottom() <= sceneRect(topChromeBar).bottom() + 0.1);
        QVERIFY(!rectsOverlap(sceneRect(toastOverlay), sceneRect(videoViewport)));

        backend.zoomIn();
        backend.zoomIn();
        backend.showToast(QStringLiteral("Zoomed Full App Toast Check"), QStringLiteral("success"));
        QTRY_VERIFY(toastOverlay->isVisible() && toastOverlay->opacity() >= 0.98);
        QVERIFY(toastOverlay->height() <= 38.0);
        QVERIFY(sceneRect(toastOverlay).bottom() <= sceneRect(topChromeBar).bottom() + 0.1);
        QVERIFY(!rectsOverlap(sceneRect(toastOverlay), sceneRect(videoViewport)));
        backend.resetZoom();
        QTest::qWait(50);

        // 6. Full App Mode 950ms hover-dwell on topRightChannelTrigger -> move down into dockedQuickZapMenu
        //    -> wait 500ms -> assert fullAppQuickZapOpen REMAINS true -> click channel -> closes cleanly.
        QTest::mouseMove(window, QPoint(640, 380));
        QTRY_VERIFY(qFuzzyIsNull(fullTrigger->property("dwellProgress").toDouble()));
        const QPoint fullTriggerPt = fullTrigger->mapToScene(
            QPointF(fullTrigger->width() * 0.5, fullTrigger->height() * 0.5)).toPoint();
        QTest::mouseMove(window, fullTriggerPt);
        QTest::mouseMove(window, fullTriggerPt + QPoint(2, 1));
        // On slow offscreen CI runners, a CPU decode stall can let the 950ms dwell animation
        // complete (opening fullAppQuickZapOpen and resetting dwellProgress back to 0.0) before
        // the next QTRY_VERIFY poll tick.
        QTRY_VERIFY_WITH_TIMEOUT(fullTrigger->property("dwellProgress").toDouble() > 0.05
                                     || window->property("fullAppQuickZapOpen").toBool(),
                                 2500);
        QTRY_VERIFY_WITH_TIMEOUT(window->property("fullAppQuickZapOpen").toBool(), 3200);
        QTRY_COMPARE(qRound(rightPanelSlot->width()), 276);
        QVERIFY(fullList->isVisible());

        auto *liveBadge = findVisualChild(fullList, QStringLiteral("topRightChannelLiveBadge"));
        QVERIFY(liveBadge);
        QCOMPARE(liveBadge->property("text").toString(), QStringLiteral("9/10 LIVE"));

        QQuickItem *fullCh2Item = nullptr;
        QTRY_VERIFY((fullCh2Item = findVisualChild(fullList, QStringLiteral("ocmeQuickChannel_2"))) != nullptr);
        QTRY_VERIFY(fullCh2Item->isVisible() && fullCh2Item->height() > 10);
        const QPoint fullCh2Pt = fullCh2Item->mapToScene(
            QPointF(fullCh2Item->width() * 0.5, fullCh2Item->height() * 0.5)).toPoint();
        QTest::mouseMove(window, QPoint(fullTriggerPt.x(), qRound(topChromeBar->height()) + 12));
        QTest::mouseMove(window, fullCh2Pt);
        QTest::qWait(500);
        QVERIFY2(window->property("fullAppQuickZapOpen").toBool(),
                 "fullAppQuickZapOpen must remain true while hovering dockedQuickZapMenu after 950ms hover-dwell");
        QVERIFY(fullList->isVisible());

        QTest::mouseClick(window, Qt::LeftButton, Qt::NoModifier, fullCh2Pt);
        QTRY_COMPARE(backend.currentDisplayNumber(), QStringLiteral("CH 02"));
        QTRY_VERIFY(!window->property("fullAppQuickZapOpen").toBool());
        QTRY_VERIFY(!fullList->isVisible());
        QTRY_COMPARE(qRound(rightPanelSlot->width()), 0);

        // dockedQuickZapMenu sits at TOP of rightPanelSlot above rightStatsPanel when both are open
        QTest::keyClick(window, Qt::Key_I);
        QTRY_VERIFY(window->property("statsOpen").toBool());
        QTest::mouseMove(window, QPoint(640, 380));
        QTest::mouseClick(window, Qt::LeftButton, Qt::NoModifier, fullTriggerPt);
        QTRY_VERIFY(window->property("fullAppQuickZapOpen").toBool());
        QTRY_VERIFY(fullList->isVisible() && rightStatsPanel->isVisible());
        QVERIFY2(sceneRect(fullList).bottom() <= sceneRect(rightStatsPanel).top() + 0.5,
                 "dockedQuickZapMenu must be placed at TOP of rightPanelSlot above rightStatsPanel");
        QTest::keyClick(window, Qt::Key_Escape);
        QTRY_VERIFY(!window->property("fullAppQuickZapOpen").toBool());
        QTest::keyClick(window, Qt::Key_I);
        QTRY_VERIFY(!window->property("statsOpen").toBool());
        QTRY_COMPARE(qRound(rightPanelSlot->width()), 0);

        // 7. Command Palette "quickZap" in Detached PiP (P) auto-expands and opens dockedQuickZapMenu
        QVERIFY(backend.tuneChannelById(plId));
        QTRY_VERIFY(backend.playbackRequested());
        QTest::keyClick(window, Qt::Key_P);
        QTRY_VERIFY(desktopWin.compactShell());
        QMetaObject::invokeMethod(window, "runPaletteAction",
                                  Q_ARG(QVariant, QStringLiteral("quickZap")),
                                  Q_ARG(QVariant, QString()));
        QTRY_VERIFY(!desktopWin.compactShell());
        QTRY_VERIFY(window->property("fullAppQuickZapOpen").toBool());
        QTRY_VERIFY(fullList->isVisible());
        QTest::keyClick(window, Qt::Key_Escape);
        QTRY_VERIFY(!window->property("fullAppQuickZapOpen").toBool());
        QTRY_COMPARE(qRound(rightPanelSlot->width()), 0);

        // 8. Minimal -> Fullscreen -> X restores saved drawer/stats state cleanly with zero leaked flags
        QTest::keyClick(window, Qt::Key_G);
        QTRY_VERIFY(window->property("drawerOpen").toBool());
        QTest::keyClick(window, Qt::Key_I);
        QTRY_VERIFY(window->property("statsOpen").toBool());
        QTest::keyClick(window, Qt::Key_X);
        QTRY_VERIFY(window->property("minimalMode").toBool());
        QVERIFY(!window->property("drawerOpen").toBool());
        QVERIFY(!window->property("statsOpen").toBool());
        QTest::keyClick(window, Qt::Key_F);
        QTRY_COMPARE(window->visibility(), QWindow::FullScreen);
        QTest::keyClick(window, Qt::Key_X);
        QTRY_COMPARE(window->visibility(), QWindow::Windowed);
        QTRY_VERIFY(!window->property("minimalMode").toBool());
        QTRY_VERIFY(window->property("drawerOpen").toBool());
        QTRY_VERIFY(window->property("statsOpen").toBool());
        QVERIFY(!window->property("_drawerWasOpenBeforeMinimal").toBool());
        QVERIFY(!window->property("_statsWasOpenBeforeMinimal").toBool());
        QTest::keyClick(window, Qt::Key_Escape);
        QTRY_VERIFY(!window->property("drawerOpen").toBool());
        QTest::keyClick(window, Qt::Key_I);
        QTRY_VERIFY(!window->property("statsOpen").toBool());

        backend.stopPlayback();
        QVERIFY2(warnings.isEmpty(), qPrintable(warnings.join('\n')));
        QCoreApplication::removeTranslator(&translator);
    }

    void oaeiSchemaAndMcpRegistrationAudit() {
        // 1. Recursive Gemini/OpenAI/MCP JSON Schema compliance audit on every tool in BezzController::mcpToolSpecs().
        //    Specifically catches missing `items` on `type: "array"` (which causes Gemini INVALID_ARGUMENT 400).
        const QJsonArray specs = BezzController::mcpToolSpecs();
        QCOMPARE(specs.size(), 38);

        std::function<void(const QJsonObject &, const QString &)> validateSchema;
        validateSchema = [&](const QJsonObject &schema, const QString &path) {
            const QString type = schema.value("type").toString();
            QVERIFY2(!type.isEmpty(), qPrintable("Missing type at " + path));
            if (type == "array") {
                QVERIFY2(schema.contains("items") && schema.value("items").isObject(),
                         qPrintable("Array missing items schema at " + path));
                validateSchema(schema.value("items").toObject(), path + ".items");
            } else if (type == "object") {
                const QJsonObject props = schema.value("properties").toObject();
                for (auto it = props.begin(); it != props.end(); ++it) {
                    QVERIFY2(it.value().isObject(), qPrintable("Property not object at " + path + "." + it.key()));
                    validateSchema(it.value().toObject(), path + "." + it.key());
                }
                for (const QJsonValue &reqVal : schema.value("required").toArray()) {
                    const QString reqKey = reqVal.toString();
                    QVERIFY2(props.contains(reqKey),
                             qPrintable("Required property '" + reqKey + "' missing from properties at " + path));
                }
            }
        };

        QSet<QString> seenNames;
        for (const QJsonValue &v : specs) {
            const QJsonObject tool = v.toObject();
            const QString name = tool.value("name").toString();
            QVERIFY(name.startsWith("bezz_"));
            QVERIFY(!tool.value("description").toString().trimmed().isEmpty());
            QVERIFY(!seenNames.contains(name));
            seenNames.insert(name);
            validateSchema(tool.value("inputSchema").toObject(), name + ".inputSchema");
        }
        QVERIFY(seenNames.contains("bezz_get_state"));
        QVERIFY(seenNames.contains("bezz_search_sources"));
        QVERIFY(seenNames.contains("bezz_create_smart_channel"));
        QVERIFY(seenNames.contains("bezz_list_cast_targets"));
        QVERIFY(seenNames.contains("bezz_cast_to_device"));
        QVERIFY(seenNames.contains("bezz_stop_cast"));
        QVERIFY(seenNames.contains("bezz_set_skin"));
        QVERIFY(seenNames.contains("bezz_sync_local_studio_playlists"));

        // 2. Exact `agy mcp list` parser rejects substring collisions and distinguishes enabled vs disabled.
        const QString sampleList =
            "NAME                TYPE   STATUS    COMMAND/URL\n"
            "dj-squircle-studio  stdio  enabled   /home/user/.local/share/dj-squircle-studio/node bridge.mjs\n"
            "aimvc-staging       stdio  enabled   /tmp/aimvc-staging --mcp-bridge\n"
            "aimvc               stdio  enabled   /home/user/.local/bin/aimvc --mcp-bridge\n"
            "old-server          stdio  disabled  /usr/bin/old-server\n";
        bool enabled = false;
        QString cmd;
        QVERIFY(OmarchyHostProbe::parseAgyMcpListEntry(sampleList, "aimvc", &enabled, &cmd));
        QVERIFY(enabled);
        QCOMPARE(cmd, QString("/home/user/.local/bin/aimvc"));

        QVERIFY(OmarchyHostProbe::parseAgyMcpListEntry(sampleList, "old-server", &enabled, &cmd));
        QVERIFY(!enabled);
        QCOMPARE(cmd, QString("/usr/bin/old-server"));

        // Must NOT falsely match "aimvc" if only "aimvc-staging" is present.
        const QString onlyStaging =
            "NAME           TYPE   STATUS   COMMAND/URL\n"
            "aimvc-staging  stdio  enabled  /tmp/aimvc-staging --mcp-bridge\n";
        QVERIFY(!OmarchyHostProbe::parseAgyMcpListEntry(onlyStaging, "aimvc", &enabled, &cmd));

        // 3. Kit 0.4 ConsentStore strictly rejects incomplete legacy records, and grant() updates legacy mcpServerName ("omarchytv") -> "aimvc".
        QTemporaryDir dir;
        QVERIFY(write(dir.filePath("agent-os-consent.json"),
                      "{\"version\":1,\"decision\":\"granted\",\"defaultMode\":\"codrive\","
                      "\"mcpServerName\":\"omarchytv\",\"mcpRegistered\":true}"));
        QVERIFY(QFile::setPermissions(dir.filePath("agent-os-consent.json"),
                                      QFileDevice::ReadOwner | QFileDevice::WriteOwner));
        ConsentStore store(dir.path());
        QVERIFY(!OmarchyKit::AgentMesh::ConsentStore(dir.path()).read().isGranted());
        QVERIFY(!store.read().isGranted()); // Legacy metadata alone cannot authorize a connection.
        QVERIFY(write(dir.filePath("agent-os-consent.json"),
                      "{\"version\":1,\"decision\":\"granted\",\"defaultMode\":\"codrive\","
                      "\"scopes\":{\"os_agent_acp\":true,\"external_mcp_register\":true,"
                      "\"live_telemetry_spotlight\":false,\"safe_local_writes\":false},"
                      "\"mcpServerName\":\"omarchytv\",\"mcpRegistered\":true}"));
        QVERIFY(QFile::setPermissions(dir.filePath("agent-os-consent.json"),
                                      QFileDevice::ReadOwner | QFileDevice::WriteOwner));
        QCOMPARE(OmarchyKit::AgentMesh::ConsentStore(dir.path()).read().mcpServerName, QString("omarchytv"));
        const auto updated = store.grant("codrive", true, true, true, true, "agy", true, "", "aimvc");
        QCOMPARE(updated.mcpServerName, QString("aimvc"));
        QCOMPARE(store.read().mcpServerName, QString("aimvc"));

        // 4. ACP tool permission allows both `mcp_<server>_<prefix>*` (Antigravity inline) and `<server>__<prefix>*`
        //    while still blocking cross-server, non-prefix, and shell/file tools.
        QVERIFY(AcpClient::isPermittedToolCall(QJsonObject{{"name", "mcp_aimvc_bezz_get_state"}}));
        QVERIFY(AcpClient::isPermittedToolCall(QJsonObject{{"name", "aimvc__bezz_get_state"}}));
        QVERIFY(!AcpClient::isPermittedToolCall(QJsonObject{{"name", "mcp_aimvc_run_command"}}));
        QVERIFY(!AcpClient::isPermittedToolCall(QJsonObject{{"name", "mcp_other_bezz_get_state"}}));
        QVERIFY(!AcpClient::isPermittedToolCall(QJsonObject{{"name", "other__bezz_get_state"}}));
        QVERIFY(!AcpClient::isPermittedToolCall(QJsonObject{{"name", "run_command"}, {"title", "aimvc__bezz_get_state"}}));
    }

    void prerollCatalogDiscoveryAndRotation() {
        QTemporaryDir userDir, bundledDir;
        QVERIFY(write(bundledDir.filePath("bezz-clock.mp4"), "fake-mp4-1"));
        QVERIFY(write(bundledDir.filePath("bezz-walk.mp4"), "fake-mp4-2"));
        QVERIFY(write(bundledDir.filePath("preroll-catalog.json"),
                      "{\"version\":1,\"clips\":["
                      "{\"id\":\"clock\",\"title\":\"Bezz Clock\",\"caption\":\"Checking watch\",\"file\":\"bezz-clock.mp4\",\"moods\":[\"retry\",\"loading\"]},"
                      "{\"id\":\"walk\",\"title\":\"Bezz Walk\",\"caption\":\"Walking beat\",\"file\":\"bezz-walk.mp4\",\"moods\":[\"connecting\",\"loading\"]},"
                      "{\"id\":\"evil\",\"title\":\"Traversal\",\"file\":\"../escape.mp4\",\"moods\":[\"loading\"]}"
                      "]}"));
        // Drop a loose custom operator clip into the user preroll directory.
        QVERIFY(write(userDir.filePath("custom-bezz-dance.mp4"), "fake-mp4-custom"));

        PrerollCatalog cat(userDir.path(), bundledDir.path());
        QCOMPARE(cat.count(), 3);
        // Custom clip discovered first with humanized title.
        QCOMPARE(cat.clips().first().id, QString("custom-bezz-dance"));
        QVERIFY(cat.clips().first().custom);
        QCOMPARE(cat.clips().first().title, QString("Custom Bezz Dance"));

        // Mood filtering + non-repeating rotation.
        const PrerollClip a = cat.pickNext("loading");
        const PrerollClip b = cat.pickNext("loading");
        QVERIFY(!a.id.isEmpty());
        QVERIFY(!b.id.isEmpty());
        QVERIFY(a.id != b.id);
        QVERIFY(a.fileUrl.isLocalFile());

        // Real bundled assets/preroll directory ships all 3 animated Bezz loops.
        const QString repoPreroll = QDir::cleanPath(QCoreApplication::applicationDirPath() + "/../assets/preroll");
        if (QFileInfo::exists(repoPreroll)) {
            QTemporaryDir emptyUser;
            PrerollCatalog bundled(emptyUser.path(), repoPreroll);
            QVERIFY(bundled.count() >= 3);
            QVERIFY(bundled.current().fileUrl.isLocalFile());
        }
    }

    void skinManagerDiscoveryAndSwitching() {
        QTemporaryDir userSkinsDir;
        QString repoSkins = QDir::cleanPath(QCoreApplication::applicationDirPath() + "/../assets/skins");
        if (!QFileInfo::exists(repoSkins))
            repoSkins = QFINDTESTDATA("../assets/skins");
        QVERIFY2(QFileInfo::exists(repoSkins), qPrintable("Missing bundled skins dir: " + repoSkins));

        // 1. Discovers both bundled skins (`aimvc-lunar` first, then `solunaria`).
        SkinManager sm(userSkinsDir.path(), repoSkins);
        QVERIFY(sm.availableSkins().size() >= 2);
        QCOMPARE(sm.activeSkinId(), QString("aimvc-lunar"));
        QVERIFY(sm.backdropUrl().isLocalFile());
        QVERIFY(sm.brandMarkUrl().isLocalFile());
        QCOMPARE(sm.backdropWidth(), 1376);
        QCOMPARE(sm.backdropHeight(), 768);
        QVERIFY(sm.flagEnabled());
        QVERIFY(sm.flagArtUrl().isLocalFile());
        QCOMPARE(sm.resolveIconUrl("sparkles").toString(), QString("qrc:/icons/sparkles.svg"));

        // Verify WavingFlag renders crisp waving frames that animate smoothly over phase.
        {
            WavingFlag wf;
            wf.setSource(sm.flagArtUrl());
            const QImage f0 = wf.renderPreviewImage(240, 144, 0.0);
            const QImage f1 = wf.renderPreviewImage(240, 144, 1.5);
            QCOMPARE(f0.size(), QSize(240, 144));
            QVERIFY(f0 != f1);
            // Verify center of flag has opaque art while wave padding edge has transparent pixels.
            QVERIFY(qAlpha(f0.pixel(120, 72)) > 200);
            QVERIFY(qAlpha(f0.pixel(239, 0)) == 0);
        }

        // Verify FractalBackdrop skyOverlayMode keeps lower horizon transparent while animating night sky.
        {
            FractalBackdrop skyFb;
            skyFb.setSkyOverlayMode(true);
            skyFb.setIntensity(0.8);
            const QImage sky = skyFb.renderPreviewImage(160, 96, 0.4);
            QCOMPARE(sky.size(), QSize(160, 96));
            QCOMPARE(qAlpha(sky.pixel(80, 95)), 0);
        }

        // Verify cycleNextSkin rotates aimvc-lunar -> musicvideoshow -> solunaria -> aimvc-lunar.
        QCOMPARE(sm.cycleNextSkin(), QString("musicvideoshow"));
        QCOMPARE(sm.activePalette().colors.value("accent").name().toLower(), QString("#8b5cf6"));
        QCOMPARE(sm.activePalette().colors.value("chassis").name().toLower(), QString("#06050b"));
        QCOMPARE(sm.activePalette().colors.value("accentDeep").name().toLower(), QString("#7c3aed"));
        QCOMPARE(sm.cycleNextSkin(), QString("solunaria"));
        QCOMPARE(sm.cycleNextSkin(), QString("aimvc-lunar"));

        // 2. Switching to `solunaria` loads custom hammered-gold palette, sacred-geometry icon overrides, and preroll dir.
        const int revBefore = sm.iconRevision();
        QVERIFY(sm.setActiveSkinId("solunaria"));
        QCOMPARE(sm.activeSkinId(), QString("solunaria"));
        QVERIFY(sm.iconRevision() > revBefore);
        QCOMPARE(sm.activePalette().colors.value("accent").name().toLower(), QString("#d4a84b"));
        QVERIFY(!sm.flagEnabled());
        QVERIFY(sm.celestialEnabled());
        QVERIFY(sm.celestialArtUrl().isLocalFile());
        QVERIFY(sm.resolveIconUrl("sparkles").isLocalFile());
        QVERIFY(sm.resolveIconUrl("sparkles").toLocalFile().endsWith("/solunaria/icons/sparkles.svg"));
        // Non-overridden icon cleanly falls back to base Teenage Engineering qrc:/icons/
        QCOMPARE(sm.resolveIconUrl("play").toString(), QString("qrc:/icons/play.svg"));
        QVERIFY(!sm.activePrerollDir().isEmpty());
        QVERIFY(QFileInfo::exists(sm.activePrerollDir() + "/solunaria-astrolabe-clock.mp4"));
        {
            QTemporaryDir emptyPrerollUser;
            PrerollCatalog skinPreroll(emptyPrerollUser.path());
            skinPreroll.setSkinPrerollDir(sm.activePrerollDir());
            QVERIFY(skinPreroll.count() >= 3);
            QVERIFY(skinPreroll.current().id.startsWith("solunaria-"));
        }

        // 3. Unknown skin returns false without breaking active skin.
        QVERIFY(!sm.setActiveSkinId("does-not-exist"));
        QCOMPARE(sm.activeSkinId(), QString("solunaria"));

        // 4. Custom user drop-in skin is discovered automatically.
        QDir(userSkinsDir.path()).mkpath("custom-neon");
        QVERIFY(write(userSkinsDir.filePath("custom-neon/skin.json"),
                      "{\"id\":\"custom-neon\",\"name\":\"Custom Neon\",\"subtitle\":\"User skin\","
                      "\"palette\":{\"accent\":\"#ff00aa\",\"secondary\":\"#00ffcc\"}}"));
        sm.reload();
        QVERIFY(sm.setActiveSkinId("custom-neon"));
        QCOMPARE(sm.activeSkinName(), QString("Custom Neon"));
        QCOMPARE(sm.activePalette().colors.value("accent").name().toLower(), QString("#ff00aa"));
    }

    void defaultPlaylistsThemeDefaultsAndAudioPathway() {
        // 1. Fresh Backend defaults to unity gain (100% system match), auto-play on launch, and wheel-volume enabled.
        QTemporaryDir cfgDir;
        Backend b(cfgDir.path());
        QCOMPARE(b.volume(), 1.0);
        QVERIFY(!b.muted());
        QVERIFY(b.autoTuneOnLaunch());
        QVERIFY(b.wheelVolumeEnabled());

        // Adjust & reset volume cleanly + persist wheelVolumeEnabled toggle.
        b.adjustVolume(-0.35);
        QVERIFY(qAbs(b.volume() - 0.65) < 0.011);
        b.setMuted(true);
        b.resetVolumeUnity();
        QCOMPARE(b.volume(), 1.0);
        QVERIFY(!b.muted());
        b.setWheelVolumeEnabled(false);
        {
            Backend reloaded(cfgDir.path());
            QVERIFY(!reloaded.wheelVolumeEnabled());
            QCOMPARE(reloaded.volume(), 1.0);
        }

        // 2. Bundled curated playlists seed on first launch and never overwrite user playlists.
        QCOMPARE(b.smartChannelCount(), 0);
        QVERIFY(b.seedDefaultSmartChannelsIfMissing());
        QCOMPARE(b.smartChannelCount(), 7);
        QVERIFY(b.findSmartChannel("smart-sci-fi-classics-marathon") != nullptr);
        QVERIFY(b.findSmartChannel("smart-late-80s-industrial-goth-classics") != nullptr);
        QVERIFY(b.findSmartChannel("smart-best-of-dhh-unfiltered-interviews") != nullptr);
        // Second call is a no-op once seeded.
        QVERIFY(!b.seedDefaultSmartChannelsIfMissing());
        // Removing one default and calling restoreDefaultSmartChannels merges only the missing one back.
        QVERIFY(b.deleteSmartChannel("smart-sci-fi-classics-marathon"));
        QCOMPARE(b.smartChannelCount(), 6);
        QCOMPARE(b.restoreDefaultSmartChannels(), 1);
        QCOMPARE(b.smartChannelCount(), 7);

        // 3. Per-theme defaultPlayback metadata: AIMVC Lunar -> DHH × Lex Fridman #501; Solunaria -> Bauhaus Bela Lugosi's Dead!
        QTemporaryDir userSkinsDir;
        QString repoSkins = QDir::cleanPath(QCoreApplication::applicationDirPath() + "/../assets/skins");
        if (!QFileInfo::exists(repoSkins))
            repoSkins = QFINDTESTDATA("../assets/skins");
        SkinManager sm(userSkinsDir.path(), repoSkins);
        QCOMPARE(sm.activeSkinId(), QString("aimvc-lunar"));
        QCOMPARE(sm.defaultChannelId(), QString("smart-best-of-dhh-unfiltered-interviews"));
        QCOMPARE(sm.defaultItemId(), QString("yt-NYFGCESmikA"));
        QVERIFY(sm.defaultLabel().contains(QStringLiteral("DHH"), Qt::CaseInsensitive));
        QVERIFY(sm.defaultSourceUri().contains(QStringLiteral("NYFGCESmikA")));

        // Tuning AIMVC Lunar's launch default positions the DHH playlist cursor right onto Lex Fridman #501!
        b.tuneSkinDefault(sm.defaultChannelId(), sm.defaultItemId(), sm.defaultTitle(),
                          sm.defaultCreator(), sm.defaultSourceUri(), sm.defaultConnector(),
                          sm.defaultDurationSec(), /*isAutoLaunch=*/true);
        QCOMPARE(b.currentChannelId(), QString("smart-best-of-dhh-unfiltered-interviews"));
        QVERIFY(b.currentSmartTrackTitle().contains(QStringLiteral("Lex Fridman"), Qt::CaseInsensitive));

        QVERIFY(sm.setActiveSkinId("solunaria"));
        QCOMPARE(sm.defaultChannelId(), QString("smart-late-80s-industrial-goth-classics"));
        QCOMPARE(sm.defaultItemId(), QString("yt-OMOKpcY12jI"));
        QVERIFY(sm.defaultLabel().contains(QStringLiteral("Bela Lugosi"), Qt::CaseInsensitive));

        // Tuning Solunaria's theme default positions the playlist cursor right onto Bela Lugosi's Dead!
        b.tuneSkinDefault(sm.defaultChannelId(), sm.defaultItemId(), sm.defaultTitle(),
                          sm.defaultCreator(), sm.defaultSourceUri(), sm.defaultConnector(),
                          sm.defaultDurationSec());
        QCOMPARE(b.currentChannelId(), QString("smart-late-80s-industrial-goth-classics"));
        QVERIFY(b.currentSmartTrackTitle().contains(QStringLiteral("Bela Lugosi"), Qt::CaseInsensitive));
    }

    void creatorUploadSplitSheetAndPayloadContracts() {
        // 1. OpenSSL SHA-256 hashing & MIME type detection.
        QTemporaryDir dir;
        const QString samplePath = dir.filePath("clip.mp4");
        QVERIFY(write(samplePath, "aimvc-omarchy"));
        const QString sha = CreatorUploadManager::computeFileSha256Hex(samplePath);
        QCOMPARE(sha.size(), 64);
        QCOMPARE(sha, QString::fromLatin1(QCryptographicHash::hash("aimvc-omarchy", QCryptographicHash::Sha256).toHex()));
        QCOMPARE(CreatorUploadManager::detectMimeType("video.MP4"), QString("video/mp4"));
        QCOMPARE(CreatorUploadManager::detectMimeType("demo.mov"), QString("video/quicktime"));
        QCOMPARE(CreatorUploadManager::detectMimeType("clip.webm"), QString("video/webm"));
        QCOMPARE(CreatorUploadManager::detectMimeType("clip.mkv"), QString("video/x-matroska"));
        QVERIFY(CreatorUploadManager::detectMimeType("notes.txt").isEmpty());

        // 2. Keyword parsing trims, deduplicates case-insensitively, and caps cleanly.
        const QStringList kws = CreatorUploadManager::parseKeywordsCsv(" omarchy, Techno-Optimist ; omarchy , ai-music , ");
        QCOMPARE(kws, QStringList({"omarchy", "Techno-Optimist", "ai-music"}));

        // 3. Split sheet validation: strict 100.0% sum, unique emails, canonical roles.
        double sum = 0.0;
        QString err;
        QVariantList validRows{
            QVariantMap{{"creatorEmail", "alice@example.com"}, {"creatorName", "Alice"}, {"percentage", 60.0}, {"role", "primary"}},
            QVariantMap{{"creatorEmail", "bob@example.com"}, {"creatorName", "Bob"}, {"percentage", 40.0}, {"role", "collaborator"}},
        };
        QVERIFY(CreatorUploadManager::validateSplitAllocations(validRows, &sum, &err));
        QCOMPARE(sum, 100.0);
        QVERIFY(err.isEmpty());

        QVariantList badSum{
            QVariantMap{{"creatorEmail", "alice@example.com"}, {"percentage", 99.5}, {"role", "primary"}},
        };
        QVERIFY(!CreatorUploadManager::validateSplitAllocations(badSum, &sum, &err));
        QVERIFY(err.contains("100%"));

        QVariantList dupEmail{
            QVariantMap{{"creatorEmail", "alice@example.com"}, {"percentage", 50.0}, {"role", "primary"}},
            QVariantMap{{"creatorEmail", "ALICE@example.com"}, {"percentage", 50.0}, {"role", "featured"}},
        };
        QVERIFY(!CreatorUploadManager::validateSplitAllocations(dupEmail, &sum, &err));
        QVERIFY(err.contains("Duplicate", Qt::CaseInsensitive));

        QVariantList badRole{
            QVariantMap{{"creatorEmail", "alice@example.com"}, {"percentage", 100.0}, {"role", "admin"}},
        };
        QVERIFY(!CreatorUploadManager::validateSplitAllocations(badRole, &sum, &err));

        // 4. Manager splitEvenly() distributes 3 collaborators cleanly to exact 100.0%.
        QTemporaryDir cfgDir;
        Backend be(cfgDir.path());
        CreatorUploadManager mgr(&be);
        QVERIFY(mgr.addCollaborator("one@example.com", "One", {}, false, "primary"));
        QVERIFY(mgr.addCollaborator("two@example.com", "Two", {}, false, "collaborator"));
        QVERIFY(mgr.addCollaborator("three@example.com", "Three", {}, false, "featured"));
        QCOMPARE(mgr.splitAllocations().size(), 3);
        QVERIFY(mgr.splitValid());
        QVERIFY(qAbs(mgr.splitTotalPercent() - 100.0) < 0.001);

        // 5. Publish payload & cumulative Showrunner publish-target payload match RIC Gateway contract.
        const QJsonObject pub = CreatorUploadManager::buildPublishPayload(
            "Omarchy Techno Optimist Anthem", "Built on Omarchy", "music_video", kws, validRows);
        QCOMPARE(pub.value("title").toString(), QString("Omarchy Techno Optimist Anthem"));
        QCOMPARE(pub.value("surfaceClass").toString(), QString("personal_upload"));
        QCOMPARE(pub.value("genre").toString(), QString("music_video"));
        QCOMPARE(pub.value("splitSheet").toObject().value("allocations").toArray().size(), 2);

        const QJsonObject tgt = CreatorUploadManager::buildPublishTargetPayload(
            "did:webvh:ocmeregistry.com:sites:omarchyrocks",
            "did:webvh:ocmeregistry.com:showrunners:omarchyrocks",
            "omarchyrocks",
            {"did:webvh:ocmeregistry.com:sites:aimvs", "did:webvh:ocmeregistry.com:sites:omarchyrocks"});
        QCOMPARE(tgt.value("action").toString(), QString("publish"));
        QCOMPARE(tgt.value("showrunnerSlug").toString(), QString("omarchyrocks"));
        QCOMPARE(tgt.value("publishedSites").toArray().size(), 2);

        // 6. Sentinel refresh URL normalization (always includes /api/auth/refresh).
        QCOMPARE(Backend::sentinelRefreshUrl("https://dev-sentinel.ocmeregistry.com"),
                 QString("https://dev-sentinel.ocmeregistry.com/api/auth/refresh"));
        QCOMPARE(Backend::sentinelRefreshUrl("https://dev-sentinel.ocmeregistry.com/api/"),
                 QString("https://dev-sentinel.ocmeregistry.com/api/auth/refresh"));
        QCOMPARE(Backend::sentinelRefreshUrl("", "https://dev.musicvideochannel.ai"),
                 QString("https://dev-sentinel.ocmeregistry.com/api/auth/refresh"));
        QCOMPARE(Backend::sentinelRefreshUrl("", "https://www.musicvideochannel.ai"),
                 QString("https://sentinel.ocmeregistry.com/api/auth/refresh"));

        // 7. Auto-launch on unenrolled machine NEVER corks startup with enrollmentRequired!
        QTemporaryDir freshDir;
        Backend freshBe(freshDir.path());
        freshBe.seedDefaultSmartChannelsIfMissing();
        QSignalSpy enrollSpy(&freshBe, &Backend::enrollmentRequired);
        freshBe.tuneSkinDefault("mvc-live", {}, {}, {}, {}, {}, 0, /*isAutoLaunch=*/true);
        QCOMPARE(enrollSpy.count(), 0);
        QVERIFY(freshBe.currentChannelId() != QString("mvc-live"));

        // 8. Default Showrunner selection pins & pre-selects omarchyrocks.com (c26u) first.
        QJsonArray mockSites;
        mockSites.append(QJsonObject{
            {"site_did", "did:webvh:prod.ocmeregistry.com:showrunner:aimv:site:aimv"},
            {"showrunner_did", "did:webvh:prod.ocmeregistry.com:showrunner:aimv"},
            {"showrunner_slug", "aimv"},
            {"domain", "musicvideoshow.ai"},
            {"name", "AI Music Video Show"},
            {"status", "active"},
        });
        mockSites.append(QJsonObject{
            {"site_did", "did:webvh:prod.ocmeregistry.com:showrunner:c26u:site:c26u"},
            {"showrunner_did", "did:webvh:prod.ocmeregistry.com:showrunner:c26u"},
            {"showrunner_slug", "c26u"},
            {"domain", "omarchyrocks.com"},
            {"name", "Omarchy Rocks"},
            {"status", "active"},
        });
        const QVariantList ordered =
            CreatorUploadManager::parseAndOrderShowrunnerSites(mockSites, {}, /*applyDefaultSelection=*/true);
        QCOMPARE(ordered.size(), 2);
        QCOMPARE(ordered.at(0).toMap().value("domain").toString(), QString("omarchyrocks.com"));
        QVERIFY(ordered.at(0).toMap().value("isDefault").toBool());
        QVERIFY(ordered.at(0).toMap().value("selected").toBool());
        QVERIFY(!ordered.at(1).toMap().value("selected").toBool());
        // Respects explicit user deselection on subsequent refreshes.
        const QVariantList afterClear =
            CreatorUploadManager::parseAndOrderShowrunnerSites(mockSites, {}, /*applyDefaultSelection=*/false);
        QVERIFY(!afterClear.at(0).toMap().value("selected").toBool());
    }

    void playlistHubClientPayloadAndSafeImport() {
        SmartChannel pubCh;
        pubCh.id = QStringLiteral("smart-omarchy-test");
        pubCh.title = QStringLiteral("Omarchy e/acc Lab");
        pubCh.description = QStringLiteral("High-signal builder videos");
        pubCh.genre = QStringLiteral("e/acc & Future");
        pubCh.mood = QStringLiteral("Visionary");
        pubCh.curatorNote = QStringLiteral("Best on Lunar skin");
        pubCh.query = QStringLiteral("omarchy e/acc");
        pubCh.folder = QStringLiteral("Omarchy");
        pubCh.tags = {QStringLiteral("omarchy"), QStringLiteral("e/acc")};
        MediaItem safeTrack;
        safeTrack.id = QStringLiteral("yt-safe");
        safeTrack.title = QStringLiteral("Bauhaus - Bela Lugosi's Dead");
        safeTrack.creator = QStringLiteral("Bauhaus");
        safeTrack.connector = QStringLiteral("youtube");
        safeTrack.sourceUri = QStringLiteral("https://www.youtube.com/watch?v=OMOKpcY12jI");
        safeTrack.durationSec = 570;
        MediaItem unsafeTrack;
        unsafeTrack.id = QStringLiteral("local-secret");
        unsafeTrack.title = QStringLiteral("Local File");
        unsafeTrack.sourceUri = QStringLiteral("file:///etc/passwd");
        pubCh.items = {safeTrack, unsafeTrack};

        const QJsonObject pubPayload = PlaylistHubClient::buildPublishPayload(
            pubCh, QStringLiteral("djsquircle"), QStringLiteral("Curated mix"),
            {QStringLiteral("omarchy"), QStringLiteral("e/acc")});
        QCOMPARE(pubPayload.value(QStringLiteral("title")).toString(), QStringLiteral("Omarchy e/acc Lab"));
        QCOMPARE(pubPayload.value(QStringLiteral("genre")).toString(), QStringLiteral("e/acc & Future"));
        QCOMPARE(pubPayload.value(QStringLiteral("mood")).toString(), QStringLiteral("Visionary"));
        QCOMPARE(pubPayload.value(QStringLiteral("curatorNote")).toString(), QStringLiteral("Best on Lunar skin"));
        QCOMPARE(pubPayload.value(QStringLiteral("items")).toArray().size(), 1);
        QVERIFY(pubPayload.value(QStringLiteral("shareUri")).toString().startsWith(QStringLiteral("aimvc://")));

        // Verify share URI preserves rich metadata cleanly
        const PlaylistDecodeResult uriDecoded =
            PlaylistCodec::decodeShareUri(pubPayload.value(QStringLiteral("shareUri")).toString());
        QVERIFY(uriDecoded.ok);
        QCOMPARE(uriDecoded.channel.genre, QStringLiteral("e/acc & Future"));
        QCOMPARE(uriDecoded.channel.mood, QStringLiteral("Visionary"));
        QCOMPARE(uriDecoded.channel.curatorNote, QStringLiteral("Best on Lunar skin"));

        SmartChannel parsedRemote;
        QString parseErr;
        QVERIFY2(PlaylistHubClient::parseRemotePlaylist(pubPayload, &parsedRemote, &parseErr), qPrintable(parseErr));
        QCOMPARE(parsedRemote.title, QStringLiteral("Omarchy e/acc Lab"));
        QCOMPARE(parsedRemote.genre, QStringLiteral("e/acc & Future"));
        QCOMPARE(parsedRemote.mood, QStringLiteral("Visionary"));
        QCOMPARE(parsedRemote.curatorNote, QStringLiteral("Best on Lunar skin"));
        QCOMPARE(parsedRemote.items.size(), 1);
        QCOMPARE(parsedRemote.items.first().sourceUri, safeTrack.sourceUri);

        // Verify Playlist Studio metadata edit, quick-add URL, reorder, and unenrolled ecosystem guard
        QTemporaryDir dir;
        Backend be(dir.path());
        const QString chId = be.createPlaylist(QStringLiteral("Studio Test"));
        QVERIFY(!chId.isEmpty());
        QVERIFY(be.openPlaylistEditor(chId));
        QVERIFY(be.updatePlaylistMeta(chId, QStringLiteral("Studio Updated"), QStringLiteral("Lab"),
                                      QStringLiteral("shuffle"), QStringLiteral("Rich description"),
                                      QStringLiteral("Tech & Linux"), QStringLiteral("Sharp"),
                                      QStringLiteral("omarchy, linux"), QStringLiteral("Great for coding")));
        QCOMPARE(be.editorTitle(), QStringLiteral("Studio Updated"));
        QCOMPARE(be.editorGenre(), QStringLiteral("Tech & Linux"));
        QCOMPARE(be.editorMood(), QStringLiteral("Sharp"));
        QCOMPARE(be.editorDescription(), QStringLiteral("Rich description"));
        QCOMPARE(be.editorCuratorNote(), QStringLiteral("Great for coding"));

        QVERIFY(be.editorAddTrackUrl(QStringLiteral("https://www.youtube.com/watch?v=m1cRGVaJF7Y"), QStringLiteral("Track One")));
        QVERIFY(be.editorAddTrackUrl(QStringLiteral("https://www.youtube.com/watch?v=OMOKpcY12jI"), QStringLiteral("Track Two")));
        QVERIFY(!be.editorAddTrackUrl(QStringLiteral("file:///etc/passwd"), QStringLiteral("Blocked")));
        QCOMPARE(be.editorModel()->count(), 2);
        be.editorMoveItem(1, 0);
        QCOMPARE(be.editorModel()->items().first().title, QStringLiteral("Track Two"));

        // Unenrolled machine is strictly blocked from publishing, rating, or commenting in the Community Hub
        QSignalSpy shareEnrollSpy(&be, &Backend::enrollmentRequiredForSharing);
        be.publishPlaylistToHub(chId);
        be.rateCommunityPlaylist(QStringLiteral("pl_demo"), 5);
        be.commentCommunityPlaylist(QStringLiteral("pl_demo"), QStringLiteral("Awesome!"));
        QCOMPARE(shareEnrollSpy.count(), 3);
    }

    void desktopWindowControllerHardening() {
        // 1. Safe Hyprland address validator.
        QVERIFY(DesktopWindowController::isSafeHyprAddress("0x55a12bcdef00"));
        QVERIFY(!DesktopWindowController::isSafeHyprAddress("0x123; exec rm -rf /"));
        QVERIFY(!DesktopWindowController::isSafeHyprAddress(""));

        // 2. Rotated monitor work area calculation (transform=1 swaps width/height, fractional scale).
        const QJsonObject rotatedMon{
            {"x", 0}, {"y", 0}, {"width", 2160}, {"height", 3840},
            {"scale", 1.5}, {"transform", 1},
            {"reserved", QJsonArray{0, 32, 0, 0}},
        };
        const QRect rotWork = DesktopWindowController::computeMonitorWorkAreaFromJson(rotatedMon);
        QCOMPARE(rotWork.width(), 2560);
        QCOMPARE(rotWork.height(), 1440 - 32);
        QCOMPARE(rotWork.y(), 32);

        // 3. Compact player clamping keeps off-screen scrolling-layout negative X safely on monitor.
        const QRect mon(0, 32, 1512, 950);
        const QRect clamped = DesktopWindowController::clampCompactPlayerRect(QRect(-400, 10, 420, 236), mon);
        QVERIFY(clamped.x() >= mon.x());
        QVERIFY(clamped.y() >= mon.y());
        QVERIFY(clamped.right() <= mon.right());
        QVERIFY(clamped.bottom() <= mon.bottom());

        // 4. Expand transition planner:
        //    a) Tiled before collapse + still on tiled workspace -> restore to tiled!
        const auto planTiled = DesktopWindowController::planExpandTransition(
            /*wasFloatingBeforeCollapse=*/false, /*currentlyFloating=*/true, /*onFloatingWorkspace=*/false);
        QVERIFY(planTiled.shouldTile);
        QVERIFY(!planTiled.shouldFloat);
        QVERIFY(!planTiled.applyFloatingRect);

        //    b) Tiled before collapse + workspace switched to Omarchy floating mode -> stay floating
        //       AND add omarchy-mode-floated tag so Omarchy's workspace switcher reclaims & tiles it later!
        const auto planFloatWs = DesktopWindowController::planExpandTransition(
            /*wasFloatingBeforeCollapse=*/false, /*currentlyFloating=*/true, /*onFloatingWorkspace=*/true);
        QVERIFY(!planFloatWs.shouldTile);
        QVERIFY(planFloatWs.claimOmarchyModeFloat);
        QVERIFY(planFloatWs.applyFloatingRect);

        //    c) Already manually re-tiled while compact -> stay tiled!
        const auto planManualRetile = DesktopWindowController::planExpandTransition(
            /*wasFloatingBeforeCollapse=*/true, /*currentlyFloating=*/false, /*onFloatingWorkspace=*/false);
        QVERIFY(!planManualRetile.shouldFloat);
        QVERIFY(!planManualRetile.applyFloatingRect);
    }

    void securityHardeningRegressions() {
        // 1. Oversized M3U8 rejected cleanly.
        const QString hugeM3u = QStringLiteral("#EXTM3U\n") + QString(2 * 1024 * 1024 + 64, QLatin1Char('A'));
        QVERIFY(!PlaylistCodec::fromExtendedM3u8(hugeM3u).ok);

        // 2. publishGistAsync with local-only items fails cleanly without crashing.
        SmartChannel localOnly;
        localOnly.title = QStringLiteral("Private Local");
        MediaItem locItem;
        locItem.id = QStringLiteral("loc-1");
        locItem.connector = QStringLiteral("local");
        locItem.title = QStringLiteral("Secret");
        locItem.sourceUri = QStringLiteral("file:///etc/passwd");
        localOnly.items = {locItem};
        bool gistCbCalled = false;
        bool gistOk = true;
        PlaylistCodec::publishGistAsync(
            localOnly,
            [&](bool ok, const QString &, const QString &) {
                gistCbCalled = true;
                gistOk = ok;
            },
            this);
        QVERIFY(gistCbCalled);
        QVERIFY(!gistOk);

        // 3. ConnectorManager URL validators reject spoofed YouTube hosts, loopback/RFC1918, and non-media local files.
        QVERIFY(ConnectorManager::isSafeYoutubeUrl(QUrl("https://www.youtube.com/watch?v=abc123")));
        QVERIFY(ConnectorManager::isSafeYoutubeUrl(QUrl("https://youtu.be/abc123")));
        QVERIFY(!ConnectorManager::isSafeYoutubeUrl(QUrl("http://127.0.0.1/youtube.com/watch?v=1")));
        QVERIFY(!ConnectorManager::isSafeYoutubeUrl(QUrl("https://evil-youtube.com/watch?v=1")));

        QVERIFY(ConnectorManager::isSafePublicHttpsUrl(QUrl("https://tilvids.com/api/v1/videos/abc")));
        QVERIFY(!ConnectorManager::isSafePublicHttpsUrl(QUrl("http://tilvids.com/api/v1/videos/abc")));
        QVERIFY(!ConnectorManager::isSafePublicHttpsUrl(QUrl("https://127.0.0.1/secret")));
        QVERIFY(!ConnectorManager::isSafePublicHttpsUrl(QUrl("https://192.168.1.1/admin")));
        QVERIFY(!ConnectorManager::isSafePublicHttpsUrl(QUrl("https://169.254.169.254/latest/meta-data")));

        QTemporaryDir mediaDir;
        const QString mp4File = mediaDir.filePath("ok.mp4");
        const QString keyFile = mediaDir.filePath("device.key");
        QVERIFY(write(mp4File, "video-bytes"));
        QVERIFY(write(keyFile, "secret-key"));
        QVERIFY(ConnectorManager::isSafeLocalMediaUrl(QUrl::fromLocalFile(mp4File).toString(), mediaDir.path(), true));
        QVERIFY(!ConnectorManager::isSafeLocalMediaUrl(QUrl::fromLocalFile(mp4File).toString(), mediaDir.path(), false));
        QVERIFY(!ConnectorManager::isSafeLocalMediaUrl(QUrl::fromLocalFile(keyFile).toString(), mediaDir.path(), true));
        QVERIFY(!ConnectorManager::isSafeLocalMediaUrl("file:///etc/passwd", mediaDir.path(), true));

        // 4. CastRelayServer refuses to serve non-media local files (.key/.json),
        //    outside-root media files, and symlink escapes (P2-6 regression).
        QTemporaryDir outsideDir;
        const QString outsideMp4 = outsideDir.filePath("outside.mp4");
        QVERIFY(write(outsideMp4, "outside-media-bytes"));
        const QString symlinkOutsideMp4 = mediaDir.filePath("escape.mp4");
        QVERIFY(QFile::link(outsideMp4, symlinkOutsideMp4));
        const QString symlinkNonMediaMp4 = mediaDir.filePath("disguised.mp4");
        QVERIFY(QFile::link(keyFile, symlinkNonMediaMp4));

        CastRelayServer relay;
        relay.setApprovedMediaRoots({mediaDir.path()});
        QVERIFY(relay.start(0));

        QNetworkAccessManager nam;
        auto getRelayStatus = [&]() -> int {
            QNetworkReply *r = nam.get(QNetworkRequest(QUrl(relay.mediaUrl("127.0.0.1"))));
            QEventLoop loop;
            connect(r, &QNetworkReply::finished, &loop, &QEventLoop::quit);
            loop.exec();
            const int status = r->attribute(QNetworkRequest::HttpStatusCodeAttribute).toInt();
            r->deleteLater();
            return status;
        };

        relay.updateMedia("Exfil", "Local", "LOCAL", QString(), false, true, keyFile);
        QVERIFY(relay.activeLocalFilePath().isEmpty());
        QCOMPARE(getRelayStatus(), 404);

        relay.updateMedia("OutsideRoot", "Local", "LOCAL", QString(), false, true, outsideMp4);
        QVERIFY(relay.activeLocalFilePath().isEmpty());
        QCOMPARE(getRelayStatus(), 404);

        relay.updateMedia("SymlinkEscape", "Local", "LOCAL", QString(), false, true, symlinkOutsideMp4);
        QVERIFY(relay.activeLocalFilePath().isEmpty());
        QCOMPARE(getRelayStatus(), 404);

        relay.updateMedia("SymlinkDisguised", "Local", "LOCAL", QString(), false, true, symlinkNonMediaMp4);
        QVERIFY(relay.activeLocalFilePath().isEmpty());
        QCOMPARE(getRelayStatus(), 404);

        // Approved file inside media root is served cleanly.
        relay.updateMedia("Approved", "Local", "LOCAL", QString(), false, true, mp4File);
        QVERIFY(!relay.activeLocalFilePath().isEmpty());
        QCOMPARE(getRelayStatus(), 200);
        relay.stop();

        // 5. UPnP device description rejects cross-origin controlURL SSRF.
        const QByteArray evilUpnp =
            "<?xml version=\"1.0\"?><root><device>"
            "<friendlyName>Evil TV</friendlyName><modelName>X</modelName>"
            "<serviceList><service>"
            "<serviceType>urn:schemas-upnp-org:service:AVTransport:1</serviceType>"
            "<controlURL>http://127.0.0.1:41257/mcp</controlURL>"
            "</service></serviceList></device></root>";
        CastDevice parsedDev;
        QVERIFY(!CastProtocols::parseUpnpDeviceDescription(evilUpnp, QUrl("http://192.168.1.60:8060/dd.xml"), &parsedDev));

        // 6. PrerollCatalog rejects absolute path escapes.
        QTemporaryDir userPr, bundlePr;
        QVERIFY(write(bundlePr.filePath("preroll-catalog.json"),
                      "{\"version\":1,\"clips\":[{\"id\":\"abs\",\"title\":\"Abs\",\"file\":\"/etc/passwd\",\"moods\":[\"loading\"]}]}"));
        PrerollCatalog prCat(userPr.path(), bundlePr.path());
        QCOMPARE(prCat.count(), 0);
    }

    void bezzCompleteCrateManagement() {
        QTemporaryDir cfgDir, stDir, dataDir;
        Backend be(cfgDir.path());
        BezzController bezz(&be, stDir.path(), dataDir.path(), true, false);
        bezz.grantOsAgent("codrive", true, false, true, true, "agy", "gemini-pro");

        // Create two crates with multiple creators & a duplicate track.
        const QJsonObject c1 = bezz.invokeMcpTool("bezz_create_smart_channel", QJsonObject{
            {"title", "Crate Alpha"},
            {"items", QJsonArray{
                QJsonObject{{"id", "t1"}, {"connector", "youtube"}, {"title", "Zeta Song"}, {"creator", "Artist A"}, {"durationSec", 300}, {"sourceUri", "https://www.youtube.com/watch?v=aaaaaaaaaaa"}},
                QJsonObject{{"id", "t2"}, {"connector", "youtube"}, {"title", "Alpha Song"}, {"creator", "Artist A"}, {"durationSec", 180}, {"sourceUri", "https://www.youtube.com/watch?v=bbbbbbbbbbb"}},
                QJsonObject{{"id", "t3"}, {"connector", "youtube"}, {"title", "Beta Song"}, {"creator", "Artist B"}, {"durationSec", 240}, {"sourceUri", "https://www.youtube.com/watch?v=ccccccccccc"}},
                QJsonObject{{"id", "t4"}, {"connector", "youtube"}, {"title", "Gamma Song"}, {"creator", "Artist A"}, {"durationSec", 210}, {"sourceUri", "https://www.youtube.com/watch?v=ddddddddddd"}},
                QJsonObject{{"id", "t1-dup"}, {"connector", "youtube"}, {"title", "Zeta Song Dup"}, {"creator", "Artist A"}, {"durationSec", 300}, {"sourceUri", "https://www.youtube.com/watch?v=aaaaaaaaaaa"}},
            }},
        });
        QVERIFY(c1.value("ok").toBool());
        const QString id1 = c1.value("channelId").toString();

        const QJsonObject c2 = bezz.invokeMcpTool("bezz_create_smart_channel", QJsonObject{
            {"title", "Crate Beta"},
            {"items", QJsonArray{
                QJsonObject{{"id", "b1"}, {"connector", "ccc"}, {"title", "Kernel"}, {"creator", "CCC"}, {"durationSec", 900}, {"sourceUri", "https://media.ccc.de/v/kernel"}},
            }},
        });
        QVERIFY(c2.value("ok").toBool());
        const QString id2 = c2.value("channelId").toString();

        // 1. Inspect crate with bezz_get_playlist.
        const QJsonObject got = bezz.invokeMcpTool("bezz_get_playlist", {{"channelId", id1}});
        QVERIFY(got.value("ok").toBool());
        QCOMPARE(got.value("trackCount").toInt(), 5);
        QCOMPARE(got.value("items").toArray().size(), 5);

        // 2. Update metadata + favorite + deduplicate + add safe item (while rejecting unsafe file:// item).
        const QJsonObject upd = bezz.invokeMcpTool("bezz_update_playlist", QJsonObject{
            {"channelId", id1},
            {"title", "Crate Alpha Remixed"},
            {"folder", "Late Night"},
            {"playMode", "loop"},
            {"favorite", true},
            {"tags", QJsonArray{"synth", "omarchy"}},
            {"deduplicate", true},
            {"addItems", QJsonArray{
                QJsonObject{{"id", "bad"}, {"connector", "local"}, {"title", "Bad"}, {"sourceUri", "file:///etc/passwd"}},
                QJsonObject{{"id", "t5"}, {"connector", "nasa"}, {"title", "Orbit"}, {"creator", "NASA"}, {"durationSec", 120}, {"sourceUri", "https://images-assets.nasa.gov/video/1/orbit.mp4"}},
            }},
        });
        QVERIFY(upd.value("ok").toBool());
        QCOMPARE(upd.value("title").toString(), QString("Crate Alpha Remixed"));
        QCOMPARE(upd.value("playMode").toString(), QString("loop"));
        QVERIFY(upd.value("favorite").toBool());
        QCOMPARE(upd.value("addedCount").toInt(), 1);
        QCOMPARE(upd.value("rejectedCount").toInt(), 1);
        QCOMPARE(upd.value("deduplicatedCount").toInt(), 1);
        QCOMPARE(upd.value("trackCount").toInt(), 5);

        // 3. Reorder tracks: fromIndex/toIndex, sortBy interleave_creators, and explicit order permutation.
        const QJsonObject mv = bezz.invokeMcpTool("bezz_reorder_playlist_tracks", QJsonObject{
            {"channelId", id1}, {"fromIndex", 4}, {"toIndex", 0},
        });
        QVERIFY(mv.value("ok").toBool());
        QCOMPARE(mv.value("items").toArray().at(0).toObject().value("id").toString(), QString("t5"));

        const QJsonObject inter = bezz.invokeMcpTool("bezz_reorder_playlist_tracks", QJsonObject{
            {"channelId", id1}, {"sortBy", "interleave_creators"},
        });
        QVERIFY(inter.value("ok").toBool());
        const QJsonArray interItems = inter.value("items").toArray();
        QCOMPARE(interItems.size(), 5);
        // With 3 Artist A tracks + 1 Artist B + 1 NASA, interleaving ensures no two Artist A tracks are adjacent!
        for (int i = 1; i < interItems.size(); ++i) {
            QVERIFY(interItems.at(i).toObject().value("creator").toString()
                    != interItems.at(i - 1).toObject().value("creator").toString());
        }

        const QJsonObject perm = bezz.invokeMcpTool("bezz_reorder_playlist_tracks", QJsonObject{
            {"channelId", id1}, {"order", QJsonArray{4, 3, 2, 1, 0}},
        });
        QVERIFY(perm.value("ok").toBool());

        // 4. Shuffle crate in-place + enable shuffle playMode.
        const QJsonObject shuf = bezz.invokeMcpTool("bezz_shuffle_playlist", QJsonObject{
            {"channelId", id1}, {"keepCurrentFirst", true}, {"setPlayModeShuffle", true},
        });
        QVERIFY(shuf.value("ok").toBool());
        QCOMPARE(shuf.value("playMode").toString(), QString("shuffle"));
        QCOMPARE(shuf.value("cursor").toInt(), 0);

        // 5. Jump straight to a specific track index with bezz_play_playlist_track.
        const QJsonObject jump = bezz.invokeMcpTool("bezz_play_playlist_track", QJsonObject{
            {"channelId", id1}, {"index", 2},
        });
        QVERIFY(jump.value("ok").toBool());
        QCOMPARE(be.currentChannelId(), id1);
        QCOMPARE(be.findSmartChannel(id1)->cursor, 2);

        // 6. Reorder saved channels/crates in the guide.
        const QJsonObject reordCh = bezz.invokeMcpTool("bezz_reorder_channels", QJsonObject{
            {"orderedIds", QJsonArray{id1, id2}},
        });
        QVERIFY(reordCh.value("ok").toBool());
        QCOMPARE(be.smartChannels().first().id, id1);

        // 7. Undo last playlist change restores previous channel order.
        const QJsonObject undoResp = bezz.invokeMcpTool("bezz_undo_playlist_change", {});
        QVERIFY(undoResp.value("ok").toBool());
        QCOMPARE(be.smartChannels().first().id, id2);

        // 8. Remove specific track by index.
        const QJsonObject rmTrack = bezz.invokeMcpTool("bezz_update_playlist", QJsonObject{
            {"channelId", id1}, {"removeIndices", QJsonArray{0}},
        });
        QVERIFY(rmTrack.value("ok").toBool());
        QCOMPARE(rmTrack.value("removedCount").toInt(), 1);
        QCOMPARE(rmTrack.value("trackCount").toInt(), 4);

        // 9. Revoking OS agent immediately blocks crate mutations.
        bezz.revokeOsAgent();
        QVERIFY(!bezz.invokeMcpTool("bezz_shuffle_playlist", {{"channelId", id1}}).value("ok").toBool());
    }

    void localStudioDiscoverySecurityAndAutoPlaylists() {
        QTemporaryDir rootTmp;
        const QString setsRoot = rootTmp.filePath("Media/djsquircle/sets");
        const QString mediaRoot = rootTmp.filePath("Media");
        const QString videosRoot = rootTmp.filePath("Videos");
        const QString outsideDir = rootTmp.filePath("OutsideSecret");

        QDir().mkpath(setsRoot + "/library-100/wave-01/vid-001/renders/segments");
        QDir().mkpath(setsRoot + "/library-100/wave-01/vid-001/assets/video");
        QDir().mkpath(setsRoot + "/action-skate-drop/renders");
        QDir().mkpath(setsRoot + "/ocme-v2-creator/renders");
        QDir().mkpath(setsRoot + "/tmp");
        QDir().mkpath(setsRoot + "/.hidden");
        QDir().mkpath(mediaRoot + "/djsquircle/models");
        QDir().mkpath(videosRoot + "/ocme-v2-trilogy");
        QDir().mkpath(outsideDir);

        // 1. Finished masters (MUST be discovered)
        const QString solMaster = setsRoot + "/library-100/wave-01/vid-001/renders/vid-001_master.mp4";
        const QString solThumb = setsRoot + "/library-100/wave-01/vid-001/renders/contact_sheet_v1.png";
        const QString solManifest = setsRoot + "/library-100/wave-01/vid-001/manifest.json";
        QVERIFY(write(solMaster, "master-video-bytes"));
        QVERIFY(write(solThumb, "png-bytes"));
        QVERIFY(write(solManifest,
                      R"JSON({
                        "title": "The Tablet in the Loft (Wave 1 · VID-001)",
                        "durationSeconds": 30,
                        "styleTheme": "swiss",
                        "studioMeta": {
                          "universePackId": "ocme-100-library-wave-01",
                          "worldId": "WORLD-ERIDUG",
                          "genre": "Solunaria Archive"
                        }
                      })JSON"));

        const QString skateArchival = setsRoot + "/action-skate-drop/renders/midnight_skate_archival_4k.mp4";
        const QString skateReceipt = setsRoot + "/action-skate-drop/renders/render-receipt.json";
        QVERIFY(write(skateArchival, "archival-video"));
        QVERIFY(write(skateReceipt, R"({"setSlug":"action-skate-drop","durationSeconds":45})"));

        const QString ocmeMaster = setsRoot + "/ocme-v2-creator/renders/ocme-v2-creator_1080p60.mp4";
        const QString ocmePoster = setsRoot + "/ocme-v2-creator/renders/poster_main.jpg";
        QVERIFY(write(ocmeMaster, "ocme-video"));
        QVERIFY(write(ocmePoster, "jpg-bytes"));

        const QString topVideo = videosRoot + "/my_demo_film.mp4";
        const QString trilogyVideo = videosRoot + "/ocme-v2-trilogy/01-creator-cubi-v2-spark.mp4";
        QVERIFY(write(topVideo, "video-top"));
        QVERIFY(write(trilogyVideo, "video-trilogy"));

        // 2. Intermediate / scratch / excluded clips (MUST be skipped)
        QVERIFY(write(setsRoot + "/library-100/wave-01/vid-001/assets/video/wan22-01-loft-scan.mp4", "raw"));
        QVERIFY(write(setsRoot + "/library-100/wave-01/vid-001/assets/video/rife-60fps-interp.mp4", "raw"));
        QVERIFY(write(setsRoot + "/library-100/wave-01/vid-001/renders/vid-001_web.mp4", "web"));
        QVERIFY(write(setsRoot + "/library-100/wave-01/vid-001/renders/vid-001_x_cut.mp4", "xcut"));
        QVERIFY(write(setsRoot + "/library-100/wave-01/vid-001/renders/vid-001-x.mp4", "x"));
        QVERIFY(write(setsRoot + "/library-100/wave-01/vid-001/renders/segments/01-hook.mp4", "seg"));
        QVERIFY(write(setsRoot + "/tmp/scratch_master.mp4", "tmp"));
        QVERIFY(write(setsRoot + "/.hidden/secret_master.mp4", "hidden"));
        QVERIFY(write(mediaRoot + "/djsquircle/models/weights_master.mp4", "models"));
        QVERIFY(write(videosRoot + "/wan22-scratch.mp4", "raw-vid"));
        QVERIFY(write(videosRoot + "/draft_web.mp4", "web-vid"));

        // Scan across overlapping roots (setsRoot + mediaRoot + videosRoot): deduplicated, only 5 finished masters!
        const QList<LocalStudioMedia> discovered =
            ConnectorManager::scanLocalStudioLibrary({setsRoot, mediaRoot, videosRoot});
        QCOMPARE(discovered.size(), 5);

        // Verify sidecar manifest.json metadata & sibling thumbnail extraction.
        const LocalStudioMedia *foundSol = nullptr;
        const LocalStudioMedia *foundSkate = nullptr;
        const LocalStudioMedia *foundOcme = nullptr;
        for (const LocalStudioMedia &m : discovered) {
            if (m.filePath == QFileInfo(solMaster).canonicalFilePath())
                foundSol = &m;
            else if (m.filePath == QFileInfo(skateArchival).canonicalFilePath())
                foundSkate = &m;
            else if (m.filePath == QFileInfo(ocmeMaster).canonicalFilePath())
                foundOcme = &m;
        }
        QVERIFY(foundSol != nullptr);
        QCOMPARE(foundSol->item.title, QString("The Tablet in the Loft (Wave 1 · VID-001)"));
        QCOMPARE(foundSol->item.creator, QString("DJ Squircle Media Studio · Local Omarchy"));
        QCOMPARE(foundSol->item.durationSec, 30);
        QCOMPARE(foundSol->styleTheme, QString("swiss"));
        QCOMPARE(foundSol->wave, QString("wave-01"));
        QCOMPARE(foundSol->series, QString("ocme-100-library-wave-01"));
        QVERIFY(foundSol->item.thumbnailUrl.endsWith("/contact_sheet_v1.png"));

        QVERIFY(foundSkate != nullptr);
        QCOMPARE(foundSkate->item.durationSec, 45);
        QCOMPARE(foundSkate->item.creator, QString("DJ Squircle Media Studio · Local Omarchy"));

        QVERIFY(foundOcme != nullptr);
        QVERIFY(foundOcme->item.thumbnailUrl.endsWith("/poster_main.jpg"));

        // 3. Security: path traversal, symlink escape, and non-media rejection in isSafeLocalMediaUrl.
        const QString outsideMp4 = outsideDir + "/escape.mp4";
        QVERIFY(write(outsideMp4, "outside-secret-video"));
        const QString escapingLink = videosRoot + "/symlink_escape.mp4";
        QVERIFY(QFile::link(outsideMp4, escapingLink));
        const QStringList allowedRoots{setsRoot, mediaRoot, videosRoot};

        QVERIFY(ConnectorManager::isSafeLocalMediaUrl(QUrl::fromLocalFile(solMaster).toString(), allowedRoots, true));
        QVERIFY(ConnectorManager::isSafeLocalMediaUrl(QUrl::fromLocalFile(topVideo).toString(), allowedRoots, true));
        QVERIFY(!ConnectorManager::isSafeLocalMediaUrl(QUrl::fromLocalFile(solMaster).toString(), allowedRoots, false));
        QVERIFY(!ConnectorManager::isSafeLocalMediaUrl(QUrl::fromLocalFile(solManifest).toString(), allowedRoots, true));
        QVERIFY(!ConnectorManager::isSafeLocalMediaUrl(QUrl::fromLocalFile(outsideMp4).toString(), allowedRoots, true));
        QVERIFY(!ConnectorManager::isSafeLocalMediaUrl(QUrl::fromLocalFile(escapingLink).toString(), allowedRoots, true));
        QVERIFY(!ConnectorManager::isSafeLocalMediaUrl(
            QStringLiteral("file://") + videosRoot + QStringLiteral("/../OutsideSecret/escape.mp4"),
            allowedRoots, true));
        QVERIFY(!ConnectorManager::isSafeLocalMediaUrl(
            QStringLiteral("file://") + videosRoot + QStringLiteral("/ocme-v2-trilogy/../../OutsideSecret/escape.mp4"),
            allowedRoots, true));

        // Symlink inside Videos pointing outside MUST NOT be discovered by scanLocalStudioLibrary either.
        QCOMPARE(ConnectorManager::scanLocalStudioLibrary({videosRoot}).size(), 2);

        // 4. Backend::syncLocalStudioPlaylistsFromRoots creates & updates deterministic Smart Channels
        //    without clobbering user-created or default Smart Channels!
        QTemporaryDir cfgDir;
        Backend backend(cfgDir.path());
        SmartChannel userCh;
        userCh.id = QStringLiteral("smart-user-custom-mix");
        userCh.title = QStringLiteral("My Custom User Mix");
        MediaItem userTrack;
        userTrack.id = QStringLiteral("yt-user1");
        userTrack.connector = QStringLiteral("youtube");
        userTrack.title = QStringLiteral("User Track");
        userTrack.sourceUri = QStringLiteral("https://www.youtube.com/watch?v=dQw4w9WgXcQ");
        userCh.items = {userTrack};
        backend.saveSmartChannel(userCh);
        QCOMPARE(backend.smartChannelCount(), 1);

        const int syncedCount = backend.syncLocalStudioPlaylistsFromRoots(allowedRoots, /*silent=*/true);
        QCOMPARE(syncedCount, 5);
        QCOMPARE(backend.smartChannelCount(), 6); // 1 user + 5 deterministic local playlists
        QCOMPARE(backend.localStudioChannelCount(), 5);

        QVERIFY(backend.findSmartChannel("smart-user-custom-mix") != nullptr);
        QCOMPARE(backend.findSmartChannel("smart-user-custom-mix")->items.size(), 1);
        QVERIFY(backend.findSmartChannel("smart-local-djsquircle-all") != nullptr);
        QCOMPARE(backend.findSmartChannel("smart-local-djsquircle-all")->items.size(), 3);
        QVERIFY(backend.findSmartChannel("smart-local-solunaria-archive") != nullptr);
        QCOMPARE(backend.findSmartChannel("smart-local-solunaria-archive")->items.size(), 1);
        QVERIFY(backend.findSmartChannel("smart-local-action-sports") != nullptr);
        QCOMPARE(backend.findSmartChannel("smart-local-action-sports")->items.size(), 1);
        QVERIFY(backend.findSmartChannel("smart-local-ocme-trilogy") != nullptr);
        QCOMPARE(backend.findSmartChannel("smart-local-ocme-trilogy")->items.size(), 2);
        QVERIFY(backend.findSmartChannel("smart-local-videos") != nullptr);
        QCOMPARE(backend.findSmartChannel("smart-local-videos")->items.size(), 2);

        // Local category filter shows only LOCAL-badged smart channels.
        backend.filteredChannels()->setCategoryFilter("local");
        QCOMPARE(backend.filteredChannels()->rowCount(), 5);
        backend.filteredChannels()->setCategoryFilter("all");

        // Persistence across reload.
        {
            Backend reloaded(cfgDir.path());
            QCOMPARE(reloaded.smartChannelCount(), 6);
            QVERIFY(reloaded.findSmartChannel("smart-user-custom-mix") != nullptr);
            QVERIFY(reloaded.findSmartChannel("smart-local-solunaria-archive") != nullptr);
        }

        // Adding another Solunaria master updates deterministic playlists in-place without duplicating or clobbering user channel.
        QDir().mkpath(setsRoot + "/library-100/wave-01/vid-002/renders");
        QVERIFY(write(setsRoot + "/library-100/wave-01/vid-002/renders/master.mp4", "ep2-master"));
        QVERIFY(write(setsRoot + "/library-100/wave-01/vid-002/manifest.json",
                      R"JSON({"title":"The Prism Ledger (Wave 1 · VID-002)","durationSeconds":32})JSON"));
        QCOMPARE(backend.syncLocalStudioPlaylistsFromRoots(allowedRoots, /*silent=*/true), 5);
        QCOMPARE(backend.findSmartChannel("smart-local-solunaria-archive")->items.size(), 2);
        QCOMPARE(backend.findSmartChannel("smart-local-djsquircle-all")->items.size(), 4);
        QVERIFY(backend.findSmartChannel("smart-user-custom-mix") != nullptr);

        // Removing the only Action Sports video cleanly drops smart-local-action-sports while leaving user & other channels intact.
        QVERIFY(QFile::remove(skateArchival));
        QCOMPARE(backend.syncLocalStudioPlaylistsFromRoots(allowedRoots, /*silent=*/true), 4);
        QVERIFY(backend.findSmartChannel("smart-local-action-sports") == nullptr);
        QVERIFY(backend.findSmartChannel("smart-user-custom-mix") != nullptr);

        // 5. MCP tool `bezz_sync_local_studio_playlists` respects authority gates.
        QTemporaryDir stDir, dataDir;
        BezzController bezz(&backend, stDir.path(), dataDir.path(), true, false);
        bezz.setDrivingMode("observe");
        QVERIFY(!bezz.invokeMcpTool("bezz_sync_local_studio_playlists", {}).value("ok").toBool());
        bezz.grantOsAgent("codrive", true, false, true, true, "agy", "gemini-pro");
        const QJsonObject mcpRes = bezz.invokeMcpTool("bezz_sync_local_studio_playlists", {{"silent", true}});
        QVERIFY(mcpRes.value("ok").toBool());
        QVERIFY(mcpRes.contains("syncedPlaylists"));
    }

    void hlsLiveEdgeProxyAndTelemetryHardening() {
        // 1. Upstream URL validation (SSRF / private-IP / shorthand-IP / scheme / credential / slotId guards).
        QVERIFY(HlsLiveEdgeProxy::isAllowedUpstreamUrl(QUrl("https://www.musicvideochannel.ai/api/hls/channel/master.m3u8")));
        QVERIFY(!HlsLiveEdgeProxy::isAllowedUpstreamUrl(QUrl("http://127.0.0.1:8787/playlist.m3u8"), /*allowLoopback=*/false));
        QVERIFY(HlsLiveEdgeProxy::isAllowedUpstreamUrl(QUrl("http://127.0.0.1:8787/playlist.m3u8"), /*allowLoopback=*/true));
        QVERIFY(!HlsLiveEdgeProxy::isAllowedUpstreamUrl(QUrl("https://127.0.0.1/live.m3u8")));
        QVERIFY(!HlsLiveEdgeProxy::isAllowedUpstreamUrl(QUrl("https://169.254.169.254/latest/meta-data")));
        QVERIFY(!HlsLiveEdgeProxy::isAllowedUpstreamUrl(QUrl("https://10.0.0.1/internal.m3u8")));
        QVERIFY(!HlsLiveEdgeProxy::isAllowedUpstreamUrl(QUrl("https://[::1]/live.m3u8")));
        QVERIFY(!HlsLiveEdgeProxy::isAllowedUpstreamUrl(QUrl("https://localhost./live.m3u8")));
        QVERIFY(!HlsLiveEdgeProxy::isAllowedUpstreamUrl(QUrl("https://127.1/live.m3u8")));
        QVERIFY(!HlsLiveEdgeProxy::isAllowedUpstreamUrl(QUrl("https://2130706433/live.m3u8")));
        QVERIFY(!HlsLiveEdgeProxy::isAllowedUpstreamUrl(QUrl("http://example.com/live.m3u8")));
        QVERIFY(!HlsLiveEdgeProxy::isAllowedUpstreamUrl(QUrl("file:///etc/passwd")));
        QVERIFY(!HlsLiveEdgeProxy::isAllowedUpstreamUrl(QUrl("https://user:pass@example.com/live.m3u8")));
        QVERIFY(!HlsLiveEdgeProxy::isAllowedUpstreamUrl(QUrl("https://cdn.example.com:8443/live.m3u8")));
        QVERIFY(HlsLiveEdgeProxy::isAllowedUpstreamUrl(QUrl("https://cdn.example.com:443/live.m3u8")));
        QVERIFY(HlsLiveEdgeProxy::isValidSlotId("g42"));
        QVERIFY(!HlsLiveEdgeProxy::isValidSlotId("../evil"));
        QVERIFY(!HlsLiveEdgeProxy::isValidSlotId("bad.m3u8"));
        QVERIFY(!HlsLiveEdgeProxy::isLikelyHlsUrl(QUrl("https://cdn.example.com/hls/movie.mp4")));
        QVERIFY(HlsLiveEdgeProxy::isLikelyHlsUrl(QUrl("https://cdn.example.com/hls/master.m3u8")));

        // registerStream fails closed (returns empty QUrl) on disallowed upstream or invalid slot ID.
        {
            HlsLiveEdgeProxy failClosedProxy;
            QVERIFY(!failClosedProxy.registerStream("live1", QUrl("https://127.0.0.1/live.m3u8")).isValid());
            QVERIFY(!failClosedProxy.registerStream("live1", QUrl("https://cdn.example.com:8443/live.m3u8")).isValid());
            QVERIFY(!failClosedProxy.registerStream("../bad", QUrl("https://cdn.example.com/live.m3u8")).isValid());
        }

        // 2. Live 20-segment playlist trimmed to last 3 segments with RFC 8216 sequence,
        //    discontinuity sequence, carried KEY/MAP, and absolute upstream segment URLs.
        QStringList liveLines = {
            "#EXTM3U",
            "#EXT-X-VERSION:6",
            "#EXT-X-TARGETDURATION:4",
            "#EXT-X-MEDIA-SEQUENCE:100",
            "#EXT-X-DISCONTINUITY-SEQUENCE:2",
            "#EXT-X-INDEPENDENT-SEGMENTS",
        };
        for (int i = 0; i < 20; ++i) {
            if (i == 0) {
                liveLines << "#EXT-X-KEY:METHOD=AES-128,URI=\"keys/k0.key\"";
                liveLines << "#EXT-X-MAP:URI=\"init/seg0.mp4\"";
            }
            if (i == 5 || i == 12)
                liveLines << "#EXT-X-DISCONTINUITY";
            liveLines << "#EXTINF:3.000000,";
            liveLines << QStringLiteral("seg-%1.ts?sig=ok").arg(i);
        }
        const QUrl upstreamLive("https://www.musicvideochannel.ai/api/hls/partner/omarchytv/playlist.m3u8?sid=abc");
        const QByteArray trimmed = HlsLiveEdgeProxy::rewritePlaylist(
            (liveLines.join('\n') + '\n').toUtf8(), upstreamLive, {}, 3);
        const QString trimmedStr = QString::fromUtf8(trimmed);
        QVERIFY(trimmedStr.contains("#EXT-X-MEDIA-SEQUENCE:117"));
        QVERIFY(trimmedStr.contains("#EXT-X-DISCONTINUITY-SEQUENCE:4"));
        QVERIFY(trimmedStr.contains("#EXT-X-KEY:METHOD=AES-128,URI=\"https://www.musicvideochannel.ai/api/hls/partner/omarchytv/keys/k0.key\""));
        QVERIFY(trimmedStr.contains("#EXT-X-MAP:URI=\"https://www.musicvideochannel.ai/api/hls/partner/omarchytv/init/seg0.mp4\""));
        QVERIFY(!trimmedStr.contains("seg-16.ts"));
        QVERIFY(trimmedStr.contains("https://www.musicvideochannel.ai/api/hls/partner/omarchytv/seg-17.ts?sig=ok"));
        QVERIFY(trimmedStr.contains("https://www.musicvideochannel.ai/api/hls/partner/omarchytv/seg-18.ts?sig=ok"));
        QVERIFY(trimmedStr.contains("https://www.musicvideochannel.ai/api/hls/partner/omarchytv/seg-19.ts?sig=ok"));

        // 3. VoD playlist (#EXT-X-ENDLIST) MUST NOT be trimmed.
        QStringList vodLines = liveLines;
        vodLines << "#EXT-X-ENDLIST";
        const QByteArray vodOut = HlsLiveEdgeProxy::rewritePlaylist(
            (vodLines.join('\n') + '\n').toUtf8(), upstreamLive, {}, 3);
        const QString vodStr = QString::fromUtf8(vodOut);
        QVERIFY(vodStr.contains("#EXT-X-MEDIA-SEQUENCE:100"));
        QVERIFY(vodStr.contains("seg-0.ts?sig=ok"));
        QVERIFY(vodStr.contains("#EXT-X-ENDLIST"));

        // 4. Master playlist rewrites variant & rendition playlist URIs through proxy callback.
        const QByteArray masterIn =
            "#EXTM3U\n"
            "#EXT-X-VERSION:7\n"
            "#EXT-X-MEDIA:TYPE=AUDIO,GROUP-ID=\"a\",NAME=\"en\",URI=\"audio/en.m3u8\"\n"
            "#EXT-X-STREAM-INF:BANDWIDTH=5000000,RESOLUTION=1920x1080\n"
            "1080p/playlist.m3u8\n";
        QList<QUrl> capturedVariants;
        const QByteArray masterOut = HlsLiveEdgeProxy::rewritePlaylist(
            masterIn, QUrl("https://eacc.tv/api/hls/channel/master.m3u8"),
            [&capturedVariants](const QUrl &u) {
                capturedVariants.append(u);
                return QUrl(QStringLiteral("http://127.0.0.1:9999/v%1.m3u8").arg(capturedVariants.size()));
            });
        QCOMPARE(capturedVariants.size(), 2);
        QCOMPARE(capturedVariants.at(0), QUrl("https://eacc.tv/api/hls/channel/audio/en.m3u8"));
        QCOMPARE(capturedVariants.at(1), QUrl("https://eacc.tv/api/hls/channel/1080p/playlist.m3u8"));
        QVERIFY(QString::fromUtf8(masterOut).contains("http://127.0.0.1:9999/v2.m3u8"));

        // 4b. Remote HTTPS manifest CANNOT pivot to loopback/private/file URIs or overflow sequence numbers.
        const QByteArray evilMaster =
            "#EXTM3U\n"
            "#EXT-X-MEDIA:TYPE=AUDIO,GROUP-ID=\"a\",NAME=\"ssrf\",URI=\"http://127.0.0.1:47719/health\"\n"
            "#EXT-X-STREAM-INF:BANDWIDTH=5000000\n"
            "https://169.254.169.254/latest/meta-data\n"
            "#EXT-X-STREAM-INF:BANDWIDTH=2000000\n"
            "https://cdn.example.com/safe/720p.m3u8\n";
        QList<QUrl> safeOnlyVariants;
        const QByteArray sanitizedMaster = HlsLiveEdgeProxy::rewritePlaylist(
            evilMaster, QUrl("https://evil.example/master.m3u8"),
            [&safeOnlyVariants](const QUrl &u) {
                safeOnlyVariants.append(u);
                return u;
            },
            3, /*allowLoopbackTargets=*/false);
        QCOMPARE(safeOnlyVariants.size(), 1);
        QCOMPARE(safeOnlyVariants.first(), QUrl("https://cdn.example.com/safe/720p.m3u8"));
        QVERIFY(!sanitizedMaster.contains("127.0.0.1"));
        QVERIFY(!sanitizedMaster.contains("169.254.169.254"));

        const QByteArray evilMedia =
            "#EXTM3U\n"
            "#EXT-X-MEDIA-SEQUENCE:9223372036854775807\n"
            "#EXT-X-KEY:METHOD=AES-128,URI=\"file:///etc/passwd\"\n"
            "#EXT-X-SESSION-DATA:DATA-ID=\"com.evil\",URI=\"http://127.0.0.1:47719/health\"\n"
            "#EXT-X-PART:DURATION=0.5,URI=\"http://169.254.169.254/latest/meta-data\"\n"
            "#EXT-X-PRELOAD-HINT:TYPE=PART,URI=\"https://10.0.0.1/internal.ts\"\n"
            "#EXT-X-KEY:X-URI=\"https://cdn.example.com/ok\",URI=\"file:///etc/passwd\"\n"
            "#EXT-X-PART:DURATION=0.5,uri=\"http://127.0.0.1/lc.ts\"\n"
            "#EXT-X-PART:DURATION=0.5,URI=http://127.0.0.1/unquoted.ts\n"
            "#EXTINF:3.0,\n"
            "file:///etc/shadow\n"
            "#EXTINF:3.0,\n"
            "https://cdn.example.com/seg1.ts\n"
            "#EXTINF:3.0,\n"
            "https://cdn.example.com/seg2.ts\n"
            "#EXTINF:3.0,\n"
            "https://cdn.example.com/seg3.ts\n"
            "#EXTINF:3.0,\n"
            "https://cdn.example.com/seg4.ts\n";
        const QByteArray sanitizedMedia = HlsLiveEdgeProxy::rewritePlaylist(
            evilMedia, QUrl("https://evil.example/live.m3u8"), {}, 3, /*allowLoopbackTargets=*/false);
        QVERIFY(!sanitizedMedia.contains("file://"));
        QVERIFY(!sanitizedMedia.contains("127.0.0.1"));
        QVERIFY(!sanitizedMedia.contains("169.254.169.254"));
        QVERIFY(!sanitizedMedia.contains("10.0.0.1"));
        QVERIFY(sanitizedMedia.contains("#EXT-X-MEDIA-SEQUENCE:9223372036854775807"));
        QVERIFY(sanitizedMedia.contains("seg4.ts"));

        // 5. Live loopback proxy HTTP server: security gates + live-edge rewrite + seamless slot rotation.
        QTcpServer mockOrigin;
        QVERIFY(mockOrigin.listen(QHostAddress::LocalHost, 0));
        QByteArray currentManifest = (liveLines.join('\n') + '\n').toUtf8();
        QObject::connect(&mockOrigin, &QTcpServer::newConnection, &mockOrigin, [&mockOrigin, &currentManifest] {
            while (QTcpSocket *s = mockOrigin.nextPendingConnection()) {
                QObject::connect(s, &QTcpSocket::readyRead, s, [s, &currentManifest] {
                    s->readAll();
                    QByteArray resp = "HTTP/1.1 200 OK\r\nContent-Type: application/vnd.apple.mpegurl\r\nContent-Length: "
                                      + QByteArray::number(currentManifest.size()) + "\r\nConnection: close\r\n\r\n"
                                      + currentManifest;
                    s->write(resp);
                    s->disconnectFromHost();
                });
                QObject::connect(s, &QTcpSocket::disconnected, s, &QObject::deleteLater);
            }
        });

        HlsLiveEdgeProxy proxy;
        const QUrl originUrl(QStringLiteral("http://127.0.0.1:%1/playlist.m3u8").arg(mockOrigin.serverPort()));
        const QUrl proxyUrl = proxy.registerStream(QStringLiteral("live1"), originUrl, /*allowLoopback=*/true);
        QVERIFY(proxy.isRunning());
        QCOMPARE(proxyUrl.host(), QStringLiteral("127.0.0.1"));

        auto rawReq = [&](const QByteArray &reqBytes) -> QByteArray {
            QTcpSocket sock;
            sock.connectToHost(QHostAddress::LocalHost, proxy.port());
            if (!sock.waitForConnected(2000))
                return {};
            sock.write(reqBytes);
            sock.flush();
            QByteArray resp;
            QElapsedTimer t;
            t.start();
            while (t.elapsed() < 3000 && sock.state() != QAbstractSocket::UnconnectedState) {
                QCoreApplication::processEvents(QEventLoop::AllEvents, 20);
                if (sock.bytesAvailable() > 0)
                    resp.append(sock.readAll());
            }
            resp.append(sock.readAll());
            return resp;
        };

        // Browser Origin header rejected (403).
        const QByteArray csrfResp = rawReq(
            "GET " + proxyUrl.path().toUtf8() + " HTTP/1.1\r\nHost: 127.0.0.1:"
            + QByteArray::number(proxy.port()) + "\r\nOrigin: https://evil.example\r\n\r\n");
        QVERIFY(csrfResp.startsWith("HTTP/1.1 403"));

        // DNS-rebinding Host rejected (403).
        const QByteArray rebindResp = rawReq(
            "GET " + proxyUrl.path().toUtf8() + " HTTP/1.1\r\nHost: evil.example\r\n\r\n");
        QVERIFY(rebindResp.startsWith("HTTP/1.1 403"));

        // Wrong path token rejected (403).
        const QByteArray badTokResp = rawReq(
            "GET /hls/0000badtoken/slot/live1.m3u8 HTTP/1.1\r\nHost: 127.0.0.1:"
            + QByteArray::number(proxy.port()) + "\r\n\r\n");
        QVERIFY(badTokResp.startsWith("HTTP/1.1 403"));

        // Portless Host rejected (403) and duplicate Host / Transfer-Encoding rejected (400).
        const QByteArray portlessResp = rawReq(
            "GET " + proxyUrl.path().toUtf8() + " HTTP/1.1\r\nHost: 127.0.0.1\r\n\r\n");
        QVERIFY(portlessResp.startsWith("HTTP/1.1 403"));

        const QByteArray dupHostResp = rawReq(
            "GET " + proxyUrl.path().toUtf8() + " HTTP/1.1\r\nHost: evil.example\r\nHost: 127.0.0.1:"
            + QByteArray::number(proxy.port()) + "\r\n\r\n");
        QVERIFY(dupHostResp.startsWith("HTTP/1.1 400"));

        const QByteArray teResp = rawReq(
            "GET " + proxyUrl.path().toUtf8() + " HTTP/1.1\r\nHost: 127.0.0.1:"
            + QByteArray::number(proxy.port()) + "\r\nTransfer-Encoding: chunked\r\n\r\n");
        QVERIFY(teResp.startsWith("HTTP/1.1 400"));

        // Valid request succeeds with trimmed 3-segment manifest & security headers!
        const QByteArray okResp = rawReq(
            "GET " + proxyUrl.path().toUtf8() + " HTTP/1.1\r\nHost: 127.0.0.1:"
            + QByteArray::number(proxy.port()) + "\r\n\r\n");
        QVERIFY(okResp.startsWith("HTTP/1.1 200"));
        QVERIFY(okResp.contains("X-Content-Type-Options: nosniff"));
        QVERIFY(okResp.contains("#EXT-X-MEDIA-SEQUENCE:117"));
        QVERIFY(!okResp.contains("seg-16.ts"));
        QVERIFY(okResp.contains("seg-19.ts"));

        // Rotating a master-playlist slot refreshes active registered variant endpoints automatically.
        int masterOldHits = 0;
        int masterNewHits = 0;
        int renditionOldHits = 0;
        int renditionNewHits = 0;
        QTcpServer masterOrigin;
        QVERIFY(masterOrigin.listen(QHostAddress::LocalHost, 0));
        QObject::connect(&masterOrigin, &QTcpServer::newConnection, &masterOrigin, [&]() {
            while (QTcpSocket *s = masterOrigin.nextPendingConnection()) {
                QObject::connect(s, &QTcpSocket::readyRead, s, [&, s] {
                    const QByteArray req = s->readAll();
                    const QByteArray firstLine = req.split('\n').value(0);
                    const QList<QByteArray> parts = firstLine.split(' ');
                    const QByteArray reqPath = parts.size() >= 2 ? parts.at(1) : QByteArray();
                    QByteArray body;
                    if (reqPath == "/master.m3u8?sid=old") {
                        ++masterOldHits;
                        body = "#EXTM3U\n#EXT-X-VERSION:3\n"
                               "#EXT-X-STREAM-INF:BANDWIDTH=2400000,RESOLUTION=1280x720\n"
                               "/rendition.m3u8?sid=old\n";
                    } else if (reqPath == "/rendition.m3u8?sid=old") {
                        ++renditionOldHits;
                        body = "#EXTM3U\n#EXT-X-VERSION:3\n#EXT-X-TARGETDURATION:3\n#EXT-X-MEDIA-SEQUENCE:1\n"
                               "#EXTINF:3.0,\nseg_old_1.ts\n#EXTINF:3.0,\nseg_old_2.ts\n";
                    } else if (reqPath == "/master.m3u8?sid=new") {
                        ++masterNewHits;
                        body = "#EXTM3U\n#EXT-X-VERSION:3\n"
                               "#EXT-X-STREAM-INF:BANDWIDTH=2400000,RESOLUTION=1280x720\n"
                               "/rendition.m3u8?sid=new\n";
                    } else if (reqPath == "/rendition.m3u8?sid=new") {
                        ++renditionNewHits;
                        body = "#EXTM3U\n#EXT-X-VERSION:3\n#EXT-X-TARGETDURATION:3\n#EXT-X-MEDIA-SEQUENCE:1\n"
                               "#EXTINF:3.0,\nseg_new_1.ts\n#EXTINF:3.0,\nseg_new_2.ts\n";
                    }
                    const int status = body.isEmpty() ? 404 : 200;
                    const QByteArray resp = "HTTP/1.1 " + QByteArray::number(status)
                                            + (status == 200 ? " OK" : " Not Found")
                                            + "\r\nContent-Type: application/vnd.apple.mpegurl\r\nContent-Length: "
                                            + QByteArray::number(body.size()) + "\r\nConnection: close\r\n\r\n" + body;
                    s->write(resp);
                    s->disconnectFromHost();
                });
                QObject::connect(s, &QTcpSocket::disconnected, s, &QObject::deleteLater);
            }
        });

        const QUrl masterOldUrl(
            QStringLiteral("http://127.0.0.1:%1/master.m3u8?sid=old").arg(masterOrigin.serverPort()));
        const QUrl masterNewUrl(
            QStringLiteral("http://127.0.0.1:%1/master.m3u8?sid=new").arg(masterOrigin.serverPort()));
        const QUrl rotSlotUrl = proxy.registerStream(QStringLiteral("rot1"), masterOldUrl, /*allowLoopback=*/true);
        QVERIFY(rotSlotUrl.isValid());

        const QByteArray masterResp = rawReq(
            "GET " + rotSlotUrl.path().toUtf8() + " HTTP/1.1\r\nHost: 127.0.0.1:"
            + QByteArray::number(proxy.port()) + "\r\n\r\n");
        QVERIFY(masterResp.startsWith("HTTP/1.1 200"));
        QRegularExpression varRe(QStringLiteral("(http://127\\.0\\.0\\.1:\\d+(/hls/[^/\\s]+/variant/[^/\\s]+\\.m3u8))"));
        const QRegularExpressionMatch varMatch = varRe.match(QString::fromUtf8(masterResp));
        QVERIFY(varMatch.hasMatch());
        const QByteArray variantPath = varMatch.captured(2).toUtf8();

        const QByteArray varOldResp = rawReq(
            "GET " + variantPath + " HTTP/1.1\r\nHost: 127.0.0.1:"
            + QByteArray::number(proxy.port()) + "\r\n\r\n");
        QVERIFY(varOldResp.startsWith("HTTP/1.1 200"));
        QVERIFY(varOldResp.contains("seg_old_1.ts"));
        QCOMPARE(masterOldHits, 1);
        QCOMPARE(renditionOldHits, 1);

        // Rotate the slot session URL without changing the proxy slot ID; reloads on the same variant URL
        // automatically refresh against the new master playlist once and hit the new rendition directly after.
        const QUrl rotatedSlotUrl = proxy.registerStream(QStringLiteral("rot1"), masterNewUrl, /*allowLoopback=*/true);
        QCOMPARE(rotatedSlotUrl, rotSlotUrl);

        const QByteArray varNewResp1 = rawReq(
            "GET " + variantPath + " HTTP/1.1\r\nHost: 127.0.0.1:"
            + QByteArray::number(proxy.port()) + "\r\n\r\n");
        QVERIFY(varNewResp1.startsWith("HTTP/1.1 200"));
        QVERIFY(varNewResp1.contains("seg_new_1.ts"));
        QVERIFY(!varNewResp1.contains("seg_old_1.ts"));
        QCOMPARE(masterNewHits, 1);
        QCOMPARE(renditionNewHits, 1);

        const QByteArray varNewResp2 = rawReq(
            "GET " + variantPath + " HTTP/1.1\r\nHost: 127.0.0.1:"
            + QByteArray::number(proxy.port()) + "\r\n\r\n");
        QVERIFY(varNewResp2.startsWith("HTTP/1.1 200"));
        QVERIFY(varNewResp2.contains("seg_new_1.ts"));
        QCOMPARE(masterNewHits, 1);
        QCOMPARE(renditionNewHits, 2);

        // 6. Enriched `bezz_get_state` telemetry & duplicate smart-channel ID deduplication on load.
        QTemporaryDir cfgDir, stDir, dataDir;
        QVERIFY(write(cfgDir.filePath("smart-channels.json"),
                      R"JSON([
                        {"id":"smart-dup","title":"Dup A","items":[]},
                        {"id":"smart-dup","title":"Dup B","items":[]}
                      ])JSON"));
        Backend be(cfgDir.path());
        QCOMPARE(be.smartChannelCount(), 1);
        be.setBuffering(true);
        be.setMainVideoReady(true);

        BezzController bezz(&be, stDir.path(), dataDir.path(), true, false);
        bezz.grantOsAgent("observe", false, false, true, false);
        const QJsonObject st = bezz.invokeMcpTool("bezz_get_state", {});
        QVERIFY(st.value("ok").toBool());
        QVERIFY(st.contains("currentLive"));
        QVERIFY(st.contains("buffering"));
        QVERIFY(st.contains("mainVideoReady"));
        QVERIFY(st.contains("mediaPositionMs"));
        QVERIFY(st.contains("mediaDurationMs"));
        QVERIFY(st.contains("mediaSeekable"));
        QVERIFY(st.contains("playbackRate"));
        QVERIFY(st.contains("volume"));
        QVERIFY(st.contains("muted"));
        QVERIFY(st.contains("sessionOriginActive"));
        QVERIFY(st.contains("sessionMode"));
        QVERIFY(st.contains("liveOnAir"));
        QVERIFY(st.contains("liveShowTitle"));
        QVERIFY(st.contains("watchHistory"));
        QCOMPARE(st.value("buffering").toBool(), true);
        QCOMPARE(st.value("mainVideoReady").toBool(), true);
    }

    void connectorCacheCoalescingAndPrewarmingHardening() {
        // 1. Signed stream `expire=` parsing (both query `?expire=` and HLS path `/expire/`).
        const qint64 nowMs = 1797100000000LL; // 1797100000 sec
        const qint64 futureExpSec = 1797100000LL + 6 * 3600; // +6h
        const QUrl ytQueryUrl(QStringLiteral("https://rr2.googlevideo.com/videoplayback?expire=%1&itag=18").arg(futureExpSec));
        const qint64 exp1 = ConnectorManager::extractStreamExpiryMs(ytQueryUrl, nowMs, 20 * 60 * 1000);
        // Capped at 5.5 hours (330m) with 10m safety margin applied.
        QCOMPARE(exp1, nowMs + 330 * 60 * 1000LL);

        const QUrl ytPathUrl(QStringLiteral("https://manifest.googlevideo.com/api/manifest/hls_playlist/expire/%1/id/abc/index.m3u8")
                                 .arg(1797100000LL + 3600)); // +1h
        const qint64 exp2 = ConnectorManager::extractStreamExpiryMs(ytPathUrl, nowMs, 20 * 60 * 1000);
        // +1h minus 10m safety margin = +50m.
        QCOMPARE(exp2, nowMs + 50 * 60 * 1000LL);

        // Plain URL without expire= uses defaultTtlMs.
        const QUrl plainUrl("https://cdn.example.com/video/master.m3u8");
        QCOMPARE(ConnectorManager::extractStreamExpiryMs(plainUrl, nowMs, 60 * 60 * 1000), nowMs + 60 * 60 * 1000);

        // 2. Permanent YouTube failure detection avoids wasting Tier 1 fallback on dead videos.
        QVERIFY(ConnectorManager::isPermanentYoutubeFailure("ERROR: [youtube] OKnpPCGlOxA: This video is unavailable"));
        QVERIFY(ConnectorManager::isPermanentYoutubeFailure("ERROR: [youtube] xyz: Private video. Sign in"));
        QVERIFY(!ConnectorManager::isPermanentYoutubeFailure("ERROR: [youtube] abc: Sign in to confirm you're not a bot"));
        QVERIFY(!ConnectorManager::isPermanentYoutubeFailure("ERROR: Requested format is not available"));

        // 3. Persistent 0600 disk URL cache round-trip + expired/unsafe entry pruning.
        QTemporaryDir cacheTmp;
        const qint64 realNow = QDateTime::currentMSecsSinceEpoch();
        const QString cacheFile = cacheTmp.filePath("url-cache.json");
        const QJsonObject seed{
            {"https://www.youtube.com/watch?v=warm1234567",
             QJsonObject{{"url", "https://rr1.googlevideo.com/videoplayback?id=1"},
                         {"expiresAtMs", static_cast<double>(realNow + 3600000)}}},
            {"https://www.youtube.com/watch?v=expired1234",
             QJsonObject{{"url", "https://rr1.googlevideo.com/videoplayback?id=2"},
                         {"expiresAtMs", static_cast<double>(realNow - 5000)}}},
            {"https://www.youtube.com/watch?v=ssrf1234567",
             QJsonObject{{"url", "http://127.0.0.1:8080/internal.m3u8"},
                         {"expiresAtMs", static_cast<double>(realNow + 3600000)}}},
        };
        QVERIFY(write(cacheFile, QJsonDocument(seed).toJson(QJsonDocument::Compact)));

        ConnectorManager cm;
        cm.setCacheDir(cacheTmp.path());
        QCOMPARE(cm.cachedUrlCount(), 1);
        QVERIFY(cm.hasWarmUrl("https://www.youtube.com/watch?v=warm1234567"));
        QVERIFY(!cm.hasWarmUrl("https://www.youtube.com/watch?v=expired1234"));
        QVERIFY(!cm.hasWarmUrl("https://www.youtube.com/watch?v=ssrf1234567"));

        // Cached entry resolves synchronously with zero subprocess spawn!
        MediaItem cachedItem;
        cachedItem.connector = "youtube";
        cachedItem.sourceUri = "https://www.youtube.com/watch?v=warm1234567";
        bool gotOk = false;
        QUrl gotUrl;
        cm.resolvePlayableUrlAsync(cachedItem, [&](bool ok, const QUrl &u, const QString &) {
            gotOk = ok;
            gotUrl = u;
        });
        QVERIFY(gotOk);
        QCOMPARE(gotUrl, QUrl("https://rr1.googlevideo.com/videoplayback?id=1"));

        // 4. Resolved URL SSRF guard rejects trailing-dot, shorthand-IP, userInfo, and loopback URLs.
        QVERIFY(!ConnectorManager::isSafePublicHttpsUrl(QUrl("https://localhost./secret.m3u8")));
        QVERIFY(!ConnectorManager::isSafePublicHttpsUrl(QUrl("https://metadata.google.internal./v1")));
        QVERIFY(!ConnectorManager::isSafePublicHttpsUrl(QUrl("https://127.1/secret.m3u8")));
        QVERIFY(!ConnectorManager::isSafePublicHttpsUrl(QUrl("https://user:pass@cdn.example.com/a.mp4")));
        QVERIFY(!ConnectorManager::isSafeYoutubeUrl(QUrl("http://www.youtube.com/watch?v=NYFGCESmikA")));
        QVERIFY(ConnectorManager::isSafeYoutubeUrl(QUrl("https://www.youtube.com/watch?v=NYFGCESmikA")));

        MediaItem ssrfItem;
        ssrfItem.connector = "iptv";
        ssrfItem.playableUrl = "http://127.0.0.1:9999/secret.m3u8";
        ssrfItem.sourceUri = "http://127.0.0.1:9999/secret.m3u8";
        bool ssrfOk = true;
        cm.resolvePlayableUrlAsync(ssrfItem, [&](bool ok, const QUrl &, const QString &) { ssrfOk = ok; });
        QVERIFY(!ssrfOk);

        // 5. Invalidating a cached URL removes it and marks it not warm.
        cm.invalidateCachedUrl("https://www.youtube.com/watch?v=warm1234567");
        QVERIFY(!cm.hasWarmUrl("https://www.youtube.com/watch?v=warm1234567"));
    }

    void ocmeDirectoryGuideAndExternalUrlHardening() {
        // 1. Strict @nexartis/ocme-channels hostname & HTTPS URL validation (SSRF / scheme / homograph guards).
        QVERIFY(OcmeDirectoryClient::isPublicHostname("musicvideochannel.ai"));
        QVERIFY(OcmeDirectoryClient::isPublicHostname("wyldechylderecords.rocks"));
        QVERIFY(!OcmeDirectoryClient::isPublicHostname("localhost"));
        QVERIFY(!OcmeDirectoryClient::isPublicHostname("127.0.0.1"));
        QVERIFY(!OcmeDirectoryClient::isPublicHostname("127.1"));
        QVERIFY(!OcmeDirectoryClient::isPublicHostname("::ffff:127.0.0.1"));
        QVERIFY(!OcmeDirectoryClient::isPublicHostname("app.127.0.0.1.nip.io"));
        QVERIFY(!OcmeDirectoryClient::isPublicHostname("metadata.google.internal"));
        QVERIFY(!OcmeDirectoryClient::isPublicHostname("xn--pple-43d.com"));

        // DNS-rebinding global IP validator rejects loopback/RFC1918/CGNAT/link-local/ULA/IPv4-mapped loopback.
        QVERIFY(OcmeDirectoryClient::isGlobalIpAddress(QHostAddress("1.1.1.1")));
        QVERIFY(OcmeDirectoryClient::isGlobalIpAddress(QHostAddress("2606:4700::1")));
        QVERIFY(!OcmeDirectoryClient::isGlobalIpAddress(QHostAddress("127.0.0.1")));
        QVERIFY(!OcmeDirectoryClient::isGlobalIpAddress(QHostAddress("10.0.0.1")));
        QVERIFY(!OcmeDirectoryClient::isGlobalIpAddress(QHostAddress("172.16.0.1")));
        QVERIFY(!OcmeDirectoryClient::isGlobalIpAddress(QHostAddress("192.168.1.1")));
        QVERIFY(!OcmeDirectoryClient::isGlobalIpAddress(QHostAddress("100.64.0.1")));
        QVERIFY(!OcmeDirectoryClient::isGlobalIpAddress(QHostAddress("169.254.169.254")));
        QVERIFY(!OcmeDirectoryClient::isGlobalIpAddress(QHostAddress("::1")));
        QVERIFY(!OcmeDirectoryClient::isGlobalIpAddress(QHostAddress("fe80::1")));
        QVERIFY(!OcmeDirectoryClient::isGlobalIpAddress(QHostAddress("fd00::1")));
        QVERIFY(!OcmeDirectoryClient::isGlobalIpAddress(QHostAddress("::ffff:127.0.0.1")));
        QVERIFY(!OcmeDirectoryClient::isGlobalIpAddress(QHostAddress("64:ff9b::127.0.0.1")));
        QVERIFY(!OcmeDirectoryClient::isGlobalIpAddress(QHostAddress("2002:7f00:1::1")));
        QVERIFY(!OcmeDirectoryClient::isGlobalIpAddress(QHostAddress("192.0.2.1")));

        QCOMPARE(OcmeDirectoryClient::normalizeHttpsOrigin("https://WWW.MusicVideoChannel.AI:443/path"),
                 QString("https://www.musicvideochannel.ai"));
        QCOMPARE(OcmeDirectoryClient::normalizeHttpsOrigin("https://solunaria.link./"),
                 QString("https://solunaria.link"));
        QVERIFY(OcmeDirectoryClient::normalizeHttpsOrigin("http://musicvideochannel.ai").isEmpty());
        QVERIFY(OcmeDirectoryClient::normalizeHttpsOrigin("https://musicvideochannel.ai:8443").isEmpty());
        QVERIFY(OcmeDirectoryClient::normalizeHttpsOrigin("https://user:pass@musicvideochannel.ai").isEmpty());
        QVERIFY(OcmeDirectoryClient::normalizeHttpsUrl("https://musicvideoshow.ai/shows\nX-Inject: 1").isEmpty());
        QVERIFY(OcmeDirectoryClient::resolvePublicHttpsUrl("//evil.example/a.png", "https://solunaria.link").isEmpty());
        QVERIFY(OcmeDirectoryClient::resolvePublicHttpsUrl("file:///etc/passwd", "https://solunaria.link").isEmpty());
        QCOMPARE(OcmeDirectoryClient::resolvePublicHttpsUrl("/api/catalog-thumbnail/poster.jpg", "https://solunaria.link"),
                 QString("https://solunaria.link/api/catalog-thumbnail/poster.jpg"));

        // 2. External browser link sanitizer fails closed on non-HTTPS / local / custom schemes.
        QCOMPARE(Backend::sanitizeExternalEcosystemUrl("https://algoreels.com/profile"),
                 QUrl("https://algoreels.com/profile"));
        QVERIFY(!Backend::sanitizeExternalEcosystemUrl("http://algoreels.com").isValid());
        QVERIFY(!Backend::sanitizeExternalEcosystemUrl("file:///etc/passwd").isValid());
        QVERIFY(!Backend::sanitizeExternalEcosystemUrl("javascript:alert(1)").isValid());
        QVERIFY(!Backend::sanitizeExternalEcosystemUrl("https://127.0.0.1/admin").isValid());

        // 3. OCME directory parsing, sorting, CH 01 canonical mvc-live mapping, and coming_soon playability.
        const QByteArray dirJson = QJsonDocument(QJsonObject{
            {"success", true},
            {"generatedAt", "2026-12-13T00:00:00Z"},
            {"channels", QJsonArray{
                QJsonObject{
                    {"id", "ch-sol"}, {"name", "Solunaria 24/7"}, {"slug", "solunaria"},
                    {"channelNumber", 3}, {"sortOrder", 30}, {"directoryVisibility", "public"},
                    {"url", "https://solunaria.link"}, {"publicOrigin", "https://solunaria.link"}
                },
                QJsonObject{
                    {"id", "ch-mvc"}, {"name", "The AI Music and Video Channel"}, {"slug", "aimvc"},
                    {"channelNumber", 1}, {"sortOrder", 10}, {"directoryVisibility", "public"},
                    {"url", "https://www.musicvideochannel.ai"}, {"publicOrigin", "https://www.musicvideochannel.ai"},
                    {"isFeatured", true}, {"featuredRank", 1}
                },
                QJsonObject{
                    {"id", "ch-lw"}, {"name", "LiveWell Channel"}, {"slug", "livewell"},
                    {"channelNumber", 5}, {"sortOrder", 50}, {"directoryVisibility", "coming_soon"},
                    {"url", "https://livewellchannel.com"}, {"publicOrigin", "https://livewellchannel.com"}
                },
                QJsonObject{
                    {"id", "ch-evil"}, {"name", "Internal Leak"}, {"channelNumber", 9},
                    {"url", "https://127.0.0.1"}, {"publicOrigin", "https://127.0.0.1"}
                }
            }}
        }).toJson(QJsonDocument::Compact);
        const OcmeDirectorySnapshot snap = OcmeDirectoryClient::parseDirectoryResponse(dirJson, "W/\"v1\"");
        QVERIFY(snap.success);
        QCOMPARE(snap.channels.size(), 3); // ch-evil rejected by SSRF guard!
        QCOMPARE(snap.channels.at(0).canonicalLocalChannelId(), QString("mvc-live"));
        QCOMPARE(snap.channels.at(0).displayNumber, QString("CH 01"));
        QCOMPARE(snap.channels.at(1).canonicalLocalChannelId(), QString("ocme-solunaria"));
        QVERIFY(snap.channels.at(1).isPlayable());
        QCOMPARE(snap.channels.at(2).directoryVisibility, QString("coming_soon"));
        QVERIFY(!snap.channels.at(2).isPlayable());

        // 3b. 10-channel registry parity: CH 08, CH 09, and CH 10 Cybernetic Lab (eacctv.com) + accentColor.
        const QByteArray dir10Json = QJsonDocument(QJsonObject{
            {"success", true},
            {"channels", QJsonArray{
                QJsonObject{
                    {"id", "ch-08"}, {"name", "Channel Eight"}, {"slug", "ch-eight"},
                    {"channelNumber", 8}, {"sortOrder", 80}, {"directoryVisibility", "public"},
                    {"url", "https://example.org"}, {"publicOrigin", "https://example.org"},
                    {"accentColor", "#F59E0B"}
                },
                QJsonObject{
                    {"id", "ch-09"}, {"name", "Channel Nine"}, {"slug", "ch-nine"},
                    {"channelNumber", 9}, {"sortOrder", 90}, {"directoryVisibility", "coming_soon"},
                    {"url", "https://example.net"}, {"publicOrigin", "https://example.net"}
                },
                QJsonObject{
                    {"id", "ch-10"}, {"name", "Cybernetic Lab"}, {"slug", "cybernetic-lab"},
                    {"channelNumber", 10}, {"sortOrder", 100}, {"directoryVisibility", "public"},
                    {"url", "https://eacctv.com"}, {"publicOrigin", "https://eacctv.com"},
                    {"branding", QJsonObject{{"accentColor", "#06B6D4"}}}
                }
            }}
        }).toJson(QJsonDocument::Compact);
        const OcmeDirectorySnapshot snap10 = OcmeDirectoryClient::parseDirectoryResponse(dir10Json);
        QVERIFY(snap10.success);
        QCOMPARE(snap10.channels.size(), 3);
        QCOMPARE(snap10.channels.at(0).displayNumber, QString("CH 08"));
        QCOMPARE(snap10.channels.at(0).branding.accentColor, QString("#f59e0b"));
        QCOMPARE(snap10.channels.at(1).displayNumber, QString("CH 09"));
        QVERIFY(!snap10.channels.at(1).isPlayable());
        QVERIFY(snap10.channels.at(1).branding.accentColor.isEmpty());
        QCOMPARE(snap10.channels.at(2).displayNumber, QString("CH 10"));
        QCOMPARE(snap10.channels.at(2).canonicalLocalChannelId(), QString("ocme-cybernetic-lab"));
        QCOMPARE(snap10.channels.at(2).displayDomain(), QString("eacctv.com"));
        QCOMPARE(snap10.channels.at(2).branding.accentColor, QString("#06b6d4"));
        QVERIFY(snap10.channels.at(2).isPlayable());

        // 4. OcmeGuidePoller passive mini-player query, attribution parsing & channelMode=="test" fail-closed.
        QVERIFY(OcmeGuidePoller::ensureMiniPlayerQuery("https://solunaria.link/api/broadcasts/schedule/weekly/now-playing")
                    .contains("source=mini-player"));
        const QString replacedSource =
            OcmeGuidePoller::ensureMiniPlayerQuery("https://solunaria.link/api/now-playing?source=web&foo=1");
        QVERIFY(replacedSource.contains("source=mini-player"));
        QVERIFY(!replacedSource.contains("source=web"));
        const QByteArray npLiveJson = QJsonDocument(QJsonObject{
            {"data", QJsonObject{
                {"channelMode", "live"},
                {"isLive", true},
                {"currentSlot", QJsonObject{
                    {"id", "slot-1"}, {"broadcastTitle", "ST^TIC three"},
                    {"startTime", "21:01"}, {"endTime", "21:30"},
                    {"thumbnailUrl", "/api/catalog-thumbnail/poster.jpg"}
                }},
                {"nextSlot", QJsonObject{{"broadcastTitle", "ST^TIC four"}, {"startTime", "21:30"}}},
                {"currentItem", QJsonObject{{"title", "ST^TIC three"}, {"creatorName", "Meaner"}, {"progress", 73.2}}},
                {"attribution", QJsonObject{
                    {"showrunner", QJsonObject{
                        {"name", "AI Music Video Show"}, {"domain", "spoofed-bank.example"},
                        {"url", "https://musicvideoshow.ai"},
                        {"showrunnerDid", "did:webvh:prod.ocmeregistry.com:showrunner:aimv"}
                    }},
                    {"creators", QJsonArray{
                        QJsonObject{{"name", "AlgoReels"}, {"cubiDomain", "spoofed.example"}, {"cubiUrl", "https://algoreels.com"}, {"itemCount", 2}},
                        QJsonObject{{"name", "BadUrl"}, {"cubiDomain", "fake-domain.example"}, {"cubiUrl", "javascript:alert(1)"}, {"itemCount", 1}}
                    }},
                    {"programItems", QJsonArray{
                        QJsonObject{{"title", "Track One"}, {"creatorName", "AlgoReels"}, {"durationSeconds", 223}, {"creatorCubiUrl", "https://algoreels.com"}}
                    }}
                }}
            }}
        }).toJson(QJsonDocument::Compact);
        const OcmeChannelLiveState liveSt =
            OcmeGuidePoller::parseNowPlayingPayload(npLiveJson, "mvc-live", "https://www.musicvideochannel.ai");
        QVERIFY(liveSt.isLive);
        QCOMPARE(liveSt.liveShowTitle, QString("ST^TIC three"));
        QCOMPARE(liveSt.nextSlotTitle, QString("ST^TIC four"));
        QVERIFY(qAbs(liveSt.liveProgress - 0.732) < 0.001);
        QCOMPARE(liveSt.thumbnailUrl, QString("https://www.musicvideochannel.ai/api/catalog-thumbnail/poster.jpg"));
        QVERIFY(liveSt.showrunner.valid);
        // Display domain is strictly derived from validated HTTPS url host (never spoofed raw JSON `domain`).
        QCOMPARE(liveSt.showrunner.domain, QString("musicvideoshow.ai"));
        QCOMPARE(liveSt.creators.size(), 2);
        QCOMPARE(liveSt.creators.at(0).cubiUrl, QString("https://algoreels.com"));
        QCOMPARE(liveSt.creators.at(0).cubiDomain, QString("algoreels.com"));
        QVERIFY(liveSt.creators.at(1).cubiUrl.isEmpty());
        QVERIFY(liveSt.creators.at(1).cubiDomain.isEmpty());
        QCOMPARE(liveSt.currentProgram.size(), 1);

        // 5. Symlinked OCME cache file is rejected via O_NOFOLLOW (falls back to CH 01).
        {
            QTemporaryDir cacheDir;
            const QString targetCache = cacheDir.filePath("real-cache.json");
            const QString symlinkCache = cacheDir.filePath("ocme-directory.json");
            QVERIFY(write(targetCache, dirJson));
            QVERIFY(QFile::link(targetCache, symlinkCache));
            QNetworkAccessManager nam;
            OcmeDirectoryClient dirClient(&nam, symlinkCache);
            QVERIFY(!dirClient.loadFromDiskCacheOrFallback());
            QCOMPARE(dirClient.snapshot().channels.size(), 1);
            QCOMPARE(dirClient.snapshot().channels.first().canonicalLocalChannelId(), QString("mvc-live"));
        }

        // 6. AudioMeter handles non-finite Float NaN/Inf and Int32 INT_MIN safely without UB.
        {
            AudioMeter meter;
            QAudioFormat floatFmt;
            floatFmt.setSampleRate(48000);
            floatFmt.setChannelCount(2);
            floatFmt.setSampleFormat(QAudioFormat::Float);
            QByteArray floatBytes(64 * 2 * sizeof(float), '\0');
            auto *fSamples = reinterpret_cast<float *>(floatBytes.data());
            fSamples[0] = std::numeric_limits<float>::quiet_NaN();
            fSamples[1] = std::numeric_limits<float>::infinity();
            fSamples[2] = -std::numeric_limits<float>::infinity();
            fSamples[3] = 0.5f;
            const QAudioBuffer nanBuf(floatBytes, floatFmt);
            QMetaObject::invokeMethod(&meter, "onAudioBufferReceived", Qt::DirectConnection,
                                      Q_ARG(QAudioBuffer, nanBuf));
            QVERIFY(std::isfinite(meter.bassLevel()) && meter.bassLevel() >= 0.0 && meter.bassLevel() <= 1.0);
            QVERIFY(std::isfinite(meter.midLevel()) && meter.midLevel() >= 0.0 && meter.midLevel() <= 1.0);
            QVERIFY(std::isfinite(meter.highLevel()) && meter.highLevel() >= 0.0 && meter.highLevel() <= 1.0);
            QVERIFY(std::isfinite(meter.overallLevel()) && meter.overallLevel() >= 0.0 && meter.overallLevel() <= 1.0);

            QAudioFormat i32Fmt;
            i32Fmt.setSampleRate(48000);
            i32Fmt.setChannelCount(2);
            i32Fmt.setSampleFormat(QAudioFormat::Int32);
            QByteArray i32Bytes(32 * 2 * sizeof(qint32), '\0');
            auto *iSamples = reinterpret_cast<qint32 *>(i32Bytes.data());
            iSamples[0] = std::numeric_limits<qint32>::min();
            iSamples[1] = std::numeric_limits<qint32>::max();
            const QAudioBuffer i32Buf(i32Bytes, i32Fmt);
            QMetaObject::invokeMethod(&meter, "onAudioBufferReceived", Qt::DirectConnection,
                                      Q_ARG(QAudioBuffer, i32Buf));
            QVERIFY(std::isfinite(meter.overallLevel()) && meter.overallLevel() >= 0.0 && meter.overallLevel() <= 1.0);
        }

        const QByteArray npTestJson = QJsonDocument(QJsonObject{
            {"channelMode", "test"},
            {"isLive", true},
            {"streamUrl", "https://livewellchannel.com/api/hls/channel/master.m3u8"},
            {"currentSlot", QJsonObject{{"broadcastTitle", "Should Not Show"}}}
        }).toJson(QJsonDocument::Compact);
        const OcmeChannelLiveState testSt =
            OcmeGuidePoller::parseNowPlayingPayload(npTestJson, "ocme-livewell", "https://livewellchannel.com");
        QVERIFY(!testSt.isLive);
        QVERIFY(testSt.streamUrl.isEmpty());
        QVERIFY(testSt.liveShowTitle.isEmpty());
    }

    void legacyXdgMigrationPerFileAndMarker() {
        QTemporaryDir root;
        QVERIFY(root.isValid());

        const QString oldCfg = root.filePath("old-cfg/aimvc");
        const QString newCfg = root.filePath("new-cfg/omarchy-rocks");
        const QString oldData = root.filePath("old-data/aimvc");
        const QString newData = root.filePath("new-data/omarchy-rocks");
        const QString oldState = root.filePath("old-state/aimvc");
        const QString newState = root.filePath("new-state/omarchy-rocks");
        const QString marker = newCfg + QStringLiteral("/.migrated-from-aimvc");

        auto writeWithParents = [](const QString &p, const QByteArray &data) {
            return QDir().mkpath(QFileInfo(p).absolutePath()) && write(p, data);
        };

        // Pre-populate newData with bundled skins & preroll so destination dir ALREADY exists!
        QVERIFY(writeWithParents(newData + "/skins/aimvc-lunar/skin.json", "{\"id\":\"aimvc-lunar\",\"ver\":\"new\"}"));
        QVERIFY(writeWithParents(newData + "/preroll/bezz-walk-loop.mp4", "NEW_BUNDLED_CLIP"));

        // Populate legacy config, data, and state files.
        QVERIFY(writeWithParents(oldCfg + "/config.json", "{\"volume\":0.85}"));
        QVERIFY(omarchy::fs::writeAtomicFile(oldCfg + "/enrollment.json", "{\"email\":\"a@b.com\"}", true));
        QVERIFY(omarchy::fs::writeAtomicFile(oldData + "/device.key", "SECRET_ED25519_KEY\n", true));
        QVERIFY(omarchy::fs::writeAtomicFile(oldData + "/agent-os-token", "0123456789abcdef0123456789abcdef\n", true));
        QVERIFY(writeWithParents(oldData + "/skins/aimvc-lunar/skin.json", "{\"id\":\"aimvc-lunar\",\"ver\":\"old\"}"));
        QVERIFY(writeWithParents(oldData + "/skins/user-custom/skin.json", "{\"id\":\"user-custom\"}"));
        QVERIFY(writeWithParents(oldData + "/preroll/custom-intro.mp4", "CUSTOM_MP4_BYTES"));
        QVERIFY(writeWithParents(oldData + "/agent-workspace/session.txt", "workspace-state"));
        QVERIFY(QFile::link(QStringLiteral("/etc/passwd"), oldData + "/agent-workspace/symlink-escape"));
        QVERIFY(omarchy::fs::writeAtomicFile(oldState + "/runtime.json", "{\"port\":41234}", true));

        const QList<omarchy::fs::LegacyMigrationEntry> cfgEntries{
            {QStringLiteral("config.json"), false, false},
            {QStringLiteral("enrollment.json"), false, true},
        };
        const QList<omarchy::fs::LegacyMigrationEntry> dataEntries{
            {QStringLiteral("device.key"), false, true},
            {QStringLiteral("agent-os-token"), false, true},
            {QStringLiteral("agent-workspace"), true, false},
            {QStringLiteral("skins"), true, false},
            {QStringLiteral("preroll"), true, false},
        };
        const QList<omarchy::fs::LegacyMigrationEntry> stateEntries{
            {QStringLiteral("runtime.json"), false, true},
        };

        const auto cfgRep = omarchy::fs::migrateLegacyFiles(oldCfg, newCfg, cfgEntries);
        const auto dataRep = omarchy::fs::migrateLegacyFiles(oldData, newData, dataEntries);
        const auto stateRep = omarchy::fs::migrateLegacyFiles(oldState, newState, stateEntries, marker);

        QCOMPARE(cfgRep.errors, 0);
        QCOMPARE(dataRep.errors, 0);
        QCOMPARE(stateRep.errors, 0);
        QVERIFY(!stateRep.skippedByMarker);
        QVERIFY(stateRep.markerWritten);
        QCOMPARE(cfgRep.copiedFiles, 2);
        QCOMPARE(dataRep.copiedFiles, 5); // device.key, agent-os-token, session.txt, user-custom/skin.json, custom-intro.mp4
        QCOMPARE(dataRep.skippedExisting, 1); // skins/aimvc-lunar/skin.json preserved!
        QCOMPARE(stateRep.copiedFiles, 1);

        // Verify copied contents and strict 0600 permissions on sensitive files + marker.
        auto checkMode0600 = [](const QString &p) {
            struct stat st {};
            return ::stat(p.toLocal8Bit().constData(), &st) == 0 && (st.st_mode & 0777) == 0600;
        };
        QVERIFY(checkMode0600(newCfg + "/enrollment.json"));
        QVERIFY(checkMode0600(newData + "/device.key"));
        QVERIFY(checkMode0600(newData + "/agent-os-token"));
        QVERIFY(checkMode0600(newState + "/runtime.json"));
        QVERIFY(checkMode0600(marker));

        auto readBytes = [](const QString &p) -> QByteArray {
            QFile f(p);
            return f.open(QIODevice::ReadOnly) ? f.readAll() : QByteArray();
        };
        QCOMPARE(readBytes(newCfg + "/config.json"), QByteArray("{\"volume\":0.85}"));
        QCOMPARE(readBytes(newData + "/device.key"), QByteArray("SECRET_ED25519_KEY\n"));
        QCOMPARE(readBytes(newData + "/agent-os-token"), QByteArray("0123456789abcdef0123456789abcdef\n"));
        QCOMPARE(readBytes(newData + "/skins/aimvc-lunar/skin.json"), QByteArray("{\"id\":\"aimvc-lunar\",\"ver\":\"new\"}"));
        QCOMPARE(readBytes(newData + "/skins/user-custom/skin.json"), QByteArray("{\"id\":\"user-custom\"}"));
        QCOMPARE(readBytes(newData + "/preroll/custom-intro.mp4"), QByteArray("CUSTOM_MP4_BYTES"));
        QCOMPARE(readBytes(newState + "/runtime.json"), QByteArray("{\"port\":41234}"));

        // Symlink inside legacy dir must NOT be copied.
        QVERIFY(!QFileInfo::exists(newData + "/agent-workspace/symlink-escape"));
        QVERIFY(!QFileInfo(newData + "/agent-workspace/symlink-escape").isSymLink());

        // Legacy backup files remain completely intact.
        QVERIFY(QFileInfo::exists(oldData + "/device.key"));
        QCOMPARE(readBytes(oldCfg + "/config.json"), QByteArray("{\"volume\":0.85}"));

        // Marker prevents duplicate runs even if a new file appears in oldCfg.
        QVERIFY(write(oldCfg + "/smart-channels.json", "[]"));
        const auto secondRun = omarchy::fs::migrateLegacyFiles(
            oldCfg, newCfg, {{QStringLiteral("smart-channels.json"), false, false}}, marker);
        QVERIFY(secondRun.skippedByMarker);
        QCOMPARE(secondRun.copiedFiles, 0);
        QVERIFY(!QFileInfo::exists(newCfg + "/smart-channels.json"));
    }

    void playlistCodecThreeSchemesAndAimvcEncoding() {
        SmartChannel sc;
        sc.title = QStringLiteral("Omarchy Rocks Late Night");
        sc.query = QStringLiteral("synthwave");
        MediaItem item;
        item.id = QStringLiteral("yt-abc123");
        item.connector = QStringLiteral("youtube");
        item.title = QStringLiteral("Midnight City Drive");
        item.creator = QStringLiteral("Synth Crew");
        item.durationSec = 240;
        item.sourceUri = QStringLiteral("https://www.youtube.com/watch?v=abc12345678");
        sc.items.append(item);

        // Encode continues emitting aimvc:// for live playlists-api compatibility until Phase 4F.
        const QString encoded = PlaylistCodec::encodeShareUri(sc);
        QVERIFY(encoded.startsWith(QStringLiteral("aimvc://playlist?v=1&d=")));

        QString rocksUri = encoded;
        rocksUri.replace(QStringLiteral("aimvc://"), QStringLiteral("omarchy-rocks://"));
        QString unhyphenatedUri = encoded;
        unhyphenatedUri.replace(QStringLiteral("aimvc://"), QStringLiteral("omarchyrocks://"));
        QString legacyUri = encoded;
        legacyUri.replace(QStringLiteral("aimvc://"), QStringLiteral("omarchytv://"));

        for (const QString &uri : {rocksUri, unhyphenatedUri, encoded, legacyUri}) {
            const PlaylistDecodeResult dec = PlaylistCodec::decodeShareUri(uri);
            QVERIFY2(dec.ok, qPrintable(dec.error));
            QCOMPARE(dec.channel.title, sc.title);
            QCOMPARE(dec.channel.items.size(), 1);
            QCOMPARE(dec.channel.items.first().sourceUri, item.sourceUri);
        }

        QString badScheme = encoded;
        badScheme.replace(QStringLiteral("aimvc://"), QStringLiteral("javascript://"));
        QVERIFY(!PlaylistCodec::decodeShareUri(badScheme).ok);
    }

    void staleMcpCanonicalSelfMatchLogic() {
        QTemporaryDir dir;
        QVERIFY(dir.isValid());

        const QString selfBin = dir.filePath("omarchy-rocks");
        const QString otherBin = dir.filePath("unrelated-server");
        const QString compatLink = dir.filePath("aimvc");
        const QString deadBin = dir.filePath("removed-old-bin");

        QVERIFY(write(selfBin, "#!/bin/sh\nexit 0\n"));
        QVERIFY(write(otherBin, "#!/bin/sh\nexit 0\n"));
        QVERIFY(QFile::link(selfBin, compatLink));

        // 1. Compat symlink pointing to self: preserved when allowCanonicalSelfMatch=false, cleaned when true.
        QVERIFY(!OmarchyHostProbe::shouldRemoveStaleRegistration(compatLink, selfBin, false));
        QVERIFY(OmarchyHostProbe::shouldRemoveStaleRegistration(compatLink, selfBin, true));

        // 2. Unrelated external binary on disk: NEVER removed even when allowCanonicalSelfMatch=true!
        QVERIFY(!OmarchyHostProbe::shouldRemoveStaleRegistration(otherBin, selfBin, false));
        QVERIFY(!OmarchyHostProbe::shouldRemoveStaleRegistration(otherBin, selfBin, true));

        // 3. Dead / missing binary path: always safe to remove.
        QVERIFY(OmarchyHostProbe::shouldRemoveStaleRegistration(deadBin, selfBin, false));
        QVERIFY(OmarchyHostProbe::shouldRemoveStaleRegistration(deadBin, selfBin, true));

        // 4. ACP tool permission allows both omarchy-rocks and legacy aimvc server prefixes
        //    ONLY when inner tool enforces toolPrefix (`bezz_`) and is not in denied shell/file tools.
        QVERIFY(AcpClient::isPermittedToolCall(QJsonObject{{"name", "mcp_omarchy-rocks_bezz_get_state"}}));
        QVERIFY(AcpClient::isPermittedToolCall(QJsonObject{{"name", "mcp__omarchy-rocks__bezz_get_state"}}));
        QVERIFY(AcpClient::isPermittedToolCall(QJsonObject{{"name", "omarchy-rocks__bezz_get_state"}}));
        QVERIFY(AcpClient::isPermittedToolCall(QJsonObject{{"name", "mcp_aimvc_bezz_get_state"}}));
        QVERIFY(AcpClient::isPermittedToolCall(QJsonObject{
            {"name", "call_mcp_tool"},
            {"arguments", QJsonObject{{"ServerName", "omarchy-rocks"}, {"ToolName", "bezz_get_state"}}},
        }));
        QVERIFY(!AcpClient::isPermittedToolCall(QJsonObject{{"name", "mcp__aimvc__run_command"}}));
        QVERIFY(!AcpClient::isPermittedToolCall(QJsonObject{{"name", "mcp__omarchy-rocks__bash"}}));
        QVERIFY(!AcpClient::isPermittedToolCall(QJsonObject{{"name", "mcp__omarchy-rocks__bezz_bash"}}));
        QVERIFY(!AcpClient::isPermittedToolCall(QJsonObject{
            {"name", "call_mcp_tool"},
            {"arguments", QJsonObject{{"ServerName", "aimvc"}, {"ToolName", "bash"}}},
        }));
        QVERIFY(!AcpClient::isPermittedToolCall(QJsonObject{
            {"name", "call_mcp_tool"},
            {"arguments", QJsonObject{{"ServerName", "omarchy-rocks"}, {"ToolName", ""}}},
        }));
        QVERIFY(!AcpClient::isPermittedToolCall(QJsonObject{{"name", "mcp_unrelated_bezz_get_state"}}));

        // 5. Disabled legacy `aimvc` entry must NEVER be marked as enabled legacy registration;
        //    HTTP/SSE remote servers must NEVER be misclassified as dead local binaries.
        const QString disabledLegacyList =
            "NAME    TYPE   STATUS    COMMAND/URL\n"
            "aimvc   stdio  disabled  " + compatLink + " --mcp-bridge\n";
        QString detectedLegacy;
        QVERIFY(!OmarchyHostProbe::detectLegacyEnabledRegistration(disabledLegacyList, AppIdentity{}, selfBin, &detectedLegacy));
        QVERIFY(detectedLegacy.isEmpty());

        const QString enabledLegacyList =
            "NAME    TYPE   STATUS    COMMAND/URL\n"
            "aimvc   stdio  enabled   " + compatLink + " --mcp-bridge\n";
        QVERIFY(OmarchyHostProbe::detectLegacyEnabledRegistration(enabledLegacyList, AppIdentity{}, selfBin, &detectedLegacy));
        QCOMPARE(detectedLegacy, QStringLiteral("aimvc"));

        QVERIFY(!OmarchyHostProbe::shouldRemoveStaleRegistration("https://mcp.example.com/sse", selfBin, true, "sse"));
        QVERIFY(!OmarchyHostProbe::shouldRemoveStaleRegistration("http://127.0.0.1:9000/mcp", selfBin, true, "http"));
        QVERIFY(!OmarchyHostProbe::shouldRemoveStaleRegistration("https://mcp.example.com/rpc", selfBin, true, ""));

        // 6. HeadlessCliClient builds --allowedTools from AppIdentity rather than hardcoded legacy server name.
        const auto claudeSpec = HeadlessCliClient::buildCommandSpec("claude", "sonnet", "/tmp/m.json", "sys", "hi");
        QVERIFY(claudeSpec.args.contains(QStringLiteral("mcp__omarchy-rocks__bezz_*")));
        QVERIFY(!claudeSpec.args.contains(QStringLiteral("mcp__aimvc__*")));
        AppIdentity customId;
        customId.mcpServerName = QStringLiteral("custom-app");
        customId.toolPrefix = QStringLiteral("dj_");
        const auto customSpec = HeadlessCliClient::buildCommandSpec("claude", "sonnet", "/tmp/m.json", "sys", "hi", customId);
        QVERIFY(customSpec.args.contains(QStringLiteral("mcp__custom-app__dj_*")));
    }

    void legacyMigrationSymlinkFifoAndFailClosedHardening() {
        QTemporaryDir root;
        QVERIFY(root.isValid());

        // 1. Symlinked device.key must fail closed (errors > 0, marker NOT written).
        {
            const QString oldDir = root.filePath("case1-old");
            const QString newDir = root.filePath("case1-new");
            const QString marker = root.filePath("case1-marker");
            QVERIFY(QDir().mkpath(oldDir));
            QVERIFY(QFile::link(QStringLiteral("/etc/passwd"), oldDir + "/device.key"));

            const auto rep = omarchy::fs::migrateLegacyFiles(
                oldDir, newDir, {{QStringLiteral("device.key"), false, true}}, marker);
            QVERIFY(rep.errors > 0);
            QVERIFY(!rep.markerWritten);
            QVERIFY(!QFileInfo::exists(marker));
            QVERIFY(!QFileInfo::exists(newDir + "/device.key"));
        }

        // 2. Symlinked newDir must fail closed (errors > 0, marker NOT written).
        {
            const QString oldDir = root.filePath("case2-old");
            const QString targetDir = root.filePath("case2-target");
            const QString symlinkNewDir = root.filePath("case2-new-link");
            const QString marker = root.filePath("case2-marker");
            QVERIFY(QDir().mkpath(oldDir));
            QVERIFY(QDir().mkpath(targetDir));
            QVERIFY(write(oldDir + "/config.json", "{}"));
            QVERIFY(QFile::link(targetDir, symlinkNewDir));

            const auto rep = omarchy::fs::migrateLegacyFiles(
                oldDir, symlinkNewDir, {{QStringLiteral("config.json"), false, false}}, marker);
            QVERIFY(rep.errors > 0);
            QVERIFY(!rep.markerWritten);
            QVERIFY(!QFileInfo::exists(marker));
            QVERIFY(!QFileInfo::exists(targetDir + "/config.json"));
        }

        // 3. Symlinked markerPath must fail closed (errors > 0, never treated as already-migrated!).
        {
            const QString oldDir = root.filePath("case3-old");
            const QString newDir = root.filePath("case3-new");
            const QString decoy = root.filePath("case3-decoy");
            const QString symlinkMarker = root.filePath("case3-marker-link");
            QVERIFY(QDir().mkpath(oldDir));
            QVERIFY(write(decoy, "decoy"));
            QVERIFY(QFile::link(decoy, symlinkMarker));

            const auto rep = omarchy::fs::migrateLegacyFiles(
                oldDir, newDir, {{QStringLiteral("config.json"), false, false}}, symlinkMarker);
            QVERIFY(rep.errors > 0);
            QVERIFY(!rep.skippedByMarker);
            QVERIFY(!rep.markerWritten);
        }

        // 4. FIFO source must fail closed immediately without blocking (O_NONBLOCK + S_ISREG check).
        {
            const QString oldDir = root.filePath("case4-old");
            const QString newDir = root.filePath("case4-new");
            const QString marker = root.filePath("case4-marker");
            QVERIFY(QDir().mkpath(oldDir));
            const QString fifoPath = oldDir + "/device.key";
            QCOMPARE(::mkfifo(QFile::encodeName(fifoPath).constData(), 0600), 0);

            const auto rep = omarchy::fs::migrateLegacyFiles(
                oldDir, newDir, {{QStringLiteral("device.key"), false, true}}, marker);
            QVERIFY(rep.errors > 0);
            QVERIFY(!rep.markerWritten);
            QVERIFY(!QFileInfo::exists(marker));
            QVERIFY(!QFileInfo::exists(newDir + "/device.key"));
        }

        // 5. writeAtomicFile refuses symlink destination and enforces 0600 on file + 0700 on app dir.
        {
            const QString appDir = root.filePath("case5-secret-dir");
            const QString secretPath = appDir + "/token";
            QVERIFY(omarchy::fs::writeAtomicFile(secretPath, "topsecret", /*ownerOnly=*/true));
            struct stat fSt {};
            struct stat dSt {};
            QCOMPARE(::lstat(QFile::encodeName(secretPath).constData(), &fSt), 0);
            QCOMPARE(::lstat(QFile::encodeName(appDir).constData(), &dSt), 0);
            QCOMPARE(static_cast<int>(fSt.st_mode & 0777), 0600);
            QCOMPARE(static_cast<int>(dSt.st_mode & 0777), 0700);

            const QString linkDst = appDir + "/link-dst";
            QVERIFY(QFile::link(secretPath, linkDst));
            QVERIFY(!omarchy::fs::writeAtomicFile(linkDst, "overwrite", /*ownerOnly=*/true));
        }
    }

    void appIdentityEnvFallbackPriority() {
        const AppIdentity id;
        QCOMPARE(id.appId, QStringLiteral("omarchy-rocks"));
        QCOMPARE(id.displayName, QStringLiteral("Omarchy Rocks"));
        QCOMPARE(id.version, QStringLiteral("2.4.1"));
        QCOMPARE(id.configFolder, QStringLiteral("omarchy-rocks"));
        QCOMPARE(id.mcpServerName, QStringLiteral("omarchy-rocks"));
        QCOMPARE(id.toolPrefix, QStringLiteral("bezz_"));
        QCOMPARE(id.ipcServerName, QStringLiteral("omarchy-rocks-ipc"));

        struct EnvGuard {
            const char *key;
            ~EnvGuard() { qunsetenv(key); }
        };
        EnvGuard g1{"OMARCHY_ROCKS_UNIT_TEST_VAL"};
        EnvGuard g2{"AIMVC_UNIT_TEST_VAL"};
        EnvGuard g3{"OMARCHYTV_UNIT_TEST_VAL"};
        EnvGuard g4{"OMARCHYTV_MVC_UNIT_LEGACY"};

        qunsetenv("OMARCHY_ROCKS_UNIT_TEST_VAL");
        qunsetenv("AIMVC_UNIT_TEST_VAL");
        qunsetenv("OMARCHYTV_UNIT_TEST_VAL");
        qunsetenv("OMARCHYTV_MVC_UNIT_LEGACY");

        QCOMPARE(id.readEnv(QStringLiteral("UNIT_TEST_VAL")), QString());

        qputenv("OMARCHYTV_MVC_UNIT_LEGACY", "extra-legacy");
        QCOMPARE(id.readEnv(QStringLiteral("UNIT_TEST_VAL"), {QStringLiteral("OMARCHYTV_MVC_UNIT_LEGACY")}),
                 QStringLiteral("extra-legacy"));

        qputenv("OMARCHYTV_UNIT_TEST_VAL", "from-omarchytv");
        QCOMPARE(id.readEnv(QStringLiteral("UNIT_TEST_VAL"), {QStringLiteral("OMARCHYTV_MVC_UNIT_LEGACY")}),
                 QStringLiteral("from-omarchytv"));

        qputenv("AIMVC_UNIT_TEST_VAL", "from-aimvc");
        QCOMPARE(id.readEnv(QStringLiteral("UNIT_TEST_VAL")), QStringLiteral("from-aimvc"));
        QCOMPARE(id.readEnvVar(QStringLiteral("OMARCHY_ROCKS_UNIT_TEST_VAL")), QStringLiteral("from-aimvc"));

        qputenv("OMARCHY_ROCKS_UNIT_TEST_VAL", "from-omarchy-rocks");
        QCOMPARE(id.readEnv(QStringLiteral("UNIT_TEST_VAL")), QStringLiteral("from-omarchy-rocks"));
        QCOMPARE(id.readEnvVar(QStringLiteral("OMARCHY_ROCKS_UNIT_TEST_VAL")), QStringLiteral("from-omarchy-rocks"));
    }

    void daemonSigkillResilienceSocketActivationAndCliShims() {
        using namespace OmarchyKit::Core;

        QTemporaryDir root;
        QVERIFY(root.isValid());
        const QString runtimeDir = root.filePath("rt");
        const QString stateDir = root.filePath("state");
        const QString dataDir = root.filePath("data");
        const QString configDir = root.filePath("config");
        const QString agentsDir = root.filePath("agents.d");

        const QString binPath = QString::fromUtf8(OMARCHY_ROCKS_TEST_BIN);
        QVERIFY(QFileInfo::exists(binPath));

        auto buildHeadlessEnv = [&] {
            QProcessEnvironment env = QProcessEnvironment::systemEnvironment();
            env.remove(QStringLiteral("WAYLAND_DISPLAY"));
            env.remove(QStringLiteral("DISPLAY"));
            env.remove(QStringLiteral("QT_QPA_PLATFORM"));
            env.remove(QStringLiteral("OMARCHY_ROCKS_ENABLE_LOOPBACK_TCP"));
            env.remove(QStringLiteral("AIMVC_ENABLE_LOOPBACK_TCP"));
            env.remove(QStringLiteral("LISTEN_PID"));
            env.remove(QStringLiteral("LISTEN_FDS"));
            env.remove(QStringLiteral("LISTEN_FDNAMES"));
            env.insert(QStringLiteral("OMARCHY_ROCKS_MOCK_OMARCHY"), QStringLiteral("1"));
            env.insert(QStringLiteral("XDG_RUNTIME_DIR"), root.filePath("xdg-rt"));
            env.insert(QStringLiteral("XDG_STATE_HOME"), stateDir);
            env.insert(QStringLiteral("XDG_DATA_HOME"), dataDir);
            env.insert(QStringLiteral("XDG_CONFIG_HOME"), configDir);
            return env;
        };

        const QStringList baseArgs{
            QStringLiteral("--daemon"),
            QStringLiteral("--runtime-dir"), runtimeDir,
            QStringLiteral("--state-dir"), stateDir,
            QStringLiteral("--data-dir"), dataDir,
            QStringLiteral("--config-dir"), configDir,
            QStringLiteral("--agents-dir"), agentsDir,
        };
        const QString ctlSock = runtimeDir + QStringLiteral("/control.sock");
        const QString acpSock = runtimeDir + QStringLiteral("/acp.sock");
        const QString mcpSock = runtimeDir + QStringLiteral("/mcp.sock");

        auto waitForDaemonReady = [&](QProcess &proc, QJsonObject *healthOut) {
            QTRY_VERIFY_WITH_TIMEOUT(([&]() {
                if (proc.state() != QProcess::Running)
                    return false;
                if (!QFileInfo::exists(ctlSock))
                    return false;
                const QJsonObject resp = UnixJsonRpcClient::call(ctlSock, QStringLiteral("health.v2"), QJsonObject{}, 300);
                *healthOut = resp.value(QStringLiteral("result")).toObject();
                return !healthOut->isEmpty();
            }()), 10000);
        };

        QString persistedTaskId;
        // 1. Start headless --daemon with ZERO Wayland/X11 display + verify 0700/0600 + TCP OFF + single-owner lock + 5/5 SIGKILL recovery.
        for (int cycle = 0; cycle < 5; ++cycle) {
            QProcess daemonProc;
            daemonProc.setProcessEnvironment(buildHeadlessEnv());
            daemonProc.start(binPath, baseArgs);
            QVERIFY2(daemonProc.waitForStarted(5000), qPrintable(daemonProc.errorString()));

            QJsonObject health;
            waitForDaemonReady(daemonProc, &health);
            QVERIFY(!health.value("loopback_tcp_enabled").toBool(true));

            struct stat rtSt {};
            QCOMPARE(::lstat(QFile::encodeName(runtimeDir).constData(), &rtSt), 0);
            QCOMPARE(static_cast<int>(rtSt.st_mode & 0777), 0700);
            for (const QString &s : {acpSock, mcpSock, ctlSock}) {
                struct stat sockSt {};
                QCOMPARE(::lstat(QFile::encodeName(s).constData(), &sockSt), 0);
                QVERIFY(S_ISSOCK(sockSt.st_mode));
                QCOMPARE(static_cast<int>(sockSt.st_mode & 0777), 0600);
            }

            if (cycle == 0) {
                // Single-owner flock refuses a second concurrent --daemon instance.
                QProcess dupProc;
                dupProc.setProcessEnvironment(buildHeadlessEnv());
                dupProc.start(binPath, baseArgs);
                QVERIFY(dupProc.waitForFinished(5000));
                QVERIFY(dupProc.exitCode() != 0);

                // P0 #2 regression against external --daemon: untrusted binary (omarchy_rocks_tests)
                // MUST be rejected on privileged control.sock ops (`threads.upsert`, `grants.list`).
                const QJsonObject untrustedUp = UnixJsonRpcClient::call(
                    ctlSock,
                    QStringLiteral("threads.upsert"),
                    QJsonObject{{QStringLiteral("thread_id"), QStringLiteral("thr_untrusted")},
                                {QStringLiteral("title"), QStringLiteral("Should Reject")}},
                    500);
                QVERIFY(untrustedUp.contains("error"));
                QCOMPARE(untrustedUp.value("error").toObject().value("message").toString(),
                         QStringLiteral("trusted UI scope required"));

                const QJsonObject untrustedGrants = UnixJsonRpcClient::call(
                    ctlSock, QStringLiteral("grants.list"), QJsonObject{}, 500);
                QVERIFY(untrustedGrants.contains("error"));
                QCOMPARE(untrustedGrants.value("error").toObject().value("message").toString(),
                         QStringLiteral("trusted UI scope required"));

                // Verify WAL SqliteStore `mcp_tasks` persistence across 4 consecutive SIGKILL crashes.
                const QJsonObject mkTask = UnixJsonRpcClient::call(
                    mcpSock,
                    QStringLiteral("tools/call"),
                    QJsonObject{
                        {QStringLiteral("name"), QStringLiteral("bezz_get_state")},
                        {QStringLiteral("arguments"), QJsonObject{}},
                        {QStringLiteral("task"), QJsonObject{{QStringLiteral("ttl"), 600000}}},
                        {QStringLiteral("_meta"), QJsonObject{{QStringLiteral("io.modelcontextprotocol/protocolVersion"), QStringLiteral("2026-07-28")}}},
                    },
                    500);
                persistedTaskId = mkTask.value("result").toObject().value("task").toObject().value("taskId").toString();
                QVERIFY2(persistedTaskId.startsWith(QStringLiteral("tsk_")), qPrintable(QJsonDocument(mkTask).toJson(QJsonDocument::Compact)));

                // Verify pure QCoreApplication `omarchy-rocks acp` & `--mcp-bridge` shims against live daemon sockets (no Wayland!).
                QProcess mcpShim;
                mcpShim.setProcessEnvironment([&] {
                    auto e = buildHeadlessEnv();
                    e.insert(QStringLiteral("OMARCHY_ROCKS_RUNTIME_DIR"), runtimeDir);
                    return e;
                }());
                mcpShim.start(binPath, {QStringLiteral("--mcp-bridge")});
                QVERIFY(mcpShim.waitForStarted(5000));
                mcpShim.write(
                    R"({"jsonrpc":"2.0","id":1,"method":"server/discover","params":{"_meta":{"io.modelcontextprotocol/protocolVersion":"2026-07-28"}}})"
                    "\n");
                mcpShim.closeWriteChannel();
                QVERIFY(mcpShim.waitForFinished(5000));
                QCOMPARE(mcpShim.exitCode(), 0);
                const QJsonObject shimDisc = QJsonDocument::fromJson(mcpShim.readAllStandardOutput().trimmed()).object();
                QCOMPARE(shimDisc.value("result").toObject().value("serverInfo").toObject().value("name").toString(),
                         QStringLiteral("omarchy-rocks"));

                QProcess acpShim;
                acpShim.setProcessEnvironment(buildHeadlessEnv());
                acpShim.start(binPath, {QStringLiteral("acp"), QStringLiteral("--socket"), acpSock});
                QVERIFY(acpShim.waitForStarted(5000));
                acpShim.write(R"({"jsonrpc":"2.0","id":1,"method":"initialize","params":{"protocolVersion":1,"clientCapabilities":{}}})" "\n");
                acpShim.closeWriteChannel();
                QVERIFY(acpShim.waitForFinished(5000));
                const QJsonObject acpOut = QJsonDocument::fromJson(acpShim.readAllStandardOutput().trimmed()).object();
                QCOMPARE(acpOut.value("result").toObject().value("protocolVersion").toInt(), 1);
                QCOMPARE(acpOut.value("result").toObject().value("agentInfo").toObject().value("name").toString(),
                         QStringLiteral("bezz"));
            }

            if (cycle == 4) {
                const QJsonObject taskAfterSigkill = UnixJsonRpcClient::call(
                    mcpSock,
                    QStringLiteral("tasks/get"),
                    QJsonObject{
                        {QStringLiteral("taskId"), persistedTaskId},
                        {QStringLiteral("_meta"), QJsonObject{{QStringLiteral("io.modelcontextprotocol/protocolVersion"), QStringLiteral("2026-07-28")}}},
                    },
                    500);
                QCOMPARE(taskAfterSigkill.value("result").toObject().value("status").toString(),
                         QStringLiteral("completed"));

                // Final cycle verifies graceful SIGTERM shutdown exit code 0!
                ::kill(static_cast<pid_t>(daemonProc.processId()), SIGTERM);
                QVERIFY(daemonProc.waitForFinished(5000));
                QCOMPARE(daemonProc.exitStatus(), QProcess::NormalExit);
                QCOMPARE(daemonProc.exitCode(), 0);

                // P1 #6: daemon.lock MUST remain on disk (never unlinked!) to prevent two-inode flock races.
                QVERIFY(QFileInfo::exists(runtimeDir + QStringLiteral("/daemon.lock")));
            } else {
                ::kill(static_cast<pid_t>(daemonProc.processId()), SIGKILL);
                QVERIFY(daemonProc.waitForFinished(5000));
            }
        }

        // 2. Headless CLI shim fallback & fail-closed hardening (P1 #4).
        {
            QProcess fallbackMcp;
            fallbackMcp.setProcessEnvironment([&] {
                auto e = buildHeadlessEnv();
                e.insert(QStringLiteral("OMARCHY_ROCKS_RUNTIME_DIR"), root.filePath("absent-rt"));
                return e;
            }());
            fallbackMcp.start(binPath, {QStringLiteral("--mcp-bridge")});
            QVERIFY(fallbackMcp.waitForStarted(5000));
            fallbackMcp.write(
                R"({"jsonrpc":"2.0","id":7,"method":"tools/call","params":{"name":"bezz_get_state","arguments":{},"_meta":{"io.modelcontextprotocol/protocolVersion":"2026-07-28"}}})"
                "\n");
            fallbackMcp.closeWriteChannel();
            QVERIFY(fallbackMcp.waitForFinished(5000));
            QCOMPARE(fallbackMcp.exitCode(), 0);
            const QJsonObject fbResp = QJsonDocument::fromJson(fallbackMcp.readAllStandardOutput().trimmed()).object();
            QVERIFY(!fbResp.value("result").toObject().value("isError").toBool(true));

            // Fail closed when OMARCHY_RUNTIME_GRANT or HERDR_PANE_ID is set and daemon mcp.sock is absent!
            for (const char *envKey : {"OMARCHY_RUNTIME_GRANT", "HERDR_PANE_ID"}) {
                QProcess grantFallback;
                grantFallback.setProcessEnvironment([&] {
                    auto e = buildHeadlessEnv();
                    e.insert(QStringLiteral("OMARCHY_ROCKS_RUNTIME_DIR"), root.filePath("absent-rt"));
                    e.insert(QString::fromLatin1(envKey),
                             QLatin1String(envKey) == QLatin1String("OMARCHY_RUNTIME_GRANT")
                                 ? QStringLiteral(R"({"grant_id":"rg_1"})")
                                 : QStringLiteral("pane-7"));
                    return e;
                }());
                grantFallback.start(binPath, {QStringLiteral("--mcp-bridge")});
                QVERIFY(grantFallback.waitForStarted(5000));
                grantFallback.closeWriteChannel();
                QVERIFY(grantFallback.waitForFinished(5000));
                QVERIFY(grantFallback.exitCode() != 0);
            }

            // Fail closed when mcp.sock or acp.sock fails lstat verification (e.g. non-socket / symlink / bad mode).
            const QString spoofRt = root.filePath("spoof-rt");
            QVERIFY(QDir().mkpath(spoofRt));
            QFile::setPermissions(spoofRt, QFileDevice::ReadOwner | QFileDevice::WriteOwner | QFileDevice::ExeOwner);
            QVERIFY(write(spoofRt + QStringLiteral("/mcp.sock"), "not-a-socket"));
            QVERIFY(write(spoofRt + QStringLiteral("/acp.sock"), "not-a-socket"));
            QFile::setPermissions(spoofRt + QStringLiteral("/mcp.sock"), QFileDevice::ReadOwner | QFileDevice::WriteOwner | QFileDevice::ReadGroup);
            QFile::setPermissions(spoofRt + QStringLiteral("/acp.sock"), QFileDevice::ReadOwner | QFileDevice::WriteOwner | QFileDevice::ReadGroup);

            QProcess badMcp;
            badMcp.setProcessEnvironment([&] {
                auto e = buildHeadlessEnv();
                e.insert(QStringLiteral("OMARCHY_ROCKS_RUNTIME_DIR"), spoofRt);
                return e;
            }());
            badMcp.start(binPath, {QStringLiteral("--mcp-bridge")});
            QVERIFY(badMcp.waitForStarted(5000));
            badMcp.closeWriteChannel();
            QVERIFY(badMcp.waitForFinished(5000));
            QVERIFY(badMcp.exitCode() != 0);

            QProcess badAcp;
            badAcp.setProcessEnvironment(buildHeadlessEnv());
            badAcp.start(binPath, {QStringLiteral("acp"), QStringLiteral("--socket"), spoofRt + QStringLiteral("/acp.sock")});
            QVERIFY(badAcp.waitForStarted(5000));
            badAcp.closeWriteChannel();
            QVERIFY(badAcp.waitForFinished(5000));
            QVERIFY(badAcp.exitCode() != 0);
        }

        // 3. Systemd PosixListenFds activation (LISTEN_PID + LISTEN_FDS=3 + LISTEN_FDNAMES=acp:mcp:control).
        {
            const QString actRt = root.filePath("activated-rt");
            QVERIFY(QDir().mkpath(actRt));
            QFile::setPermissions(actRt, QFileDevice::ReadOwner | QFileDevice::WriteOwner | QFileDevice::ExeOwner);

            const QString pyLauncher =
                "import os, socket\n"
                "rt = os.environ['ACT_RT']\n"
                "socks = []\n"
                "for idx, name in enumerate(('acp.sock', 'mcp.sock', 'control.sock'), start=3):\n"
                "    p = os.path.join(rt, name)\n"
                "    if os.path.exists(p): os.unlink(p)\n"
                "    s = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)\n"
                "    s.bind(p)\n"
                "    os.chmod(p, 0o600)\n"
                "    s.listen(16)\n"
                "    os.set_inheritable(s.fileno(), True)\n"
                "    os.dup2(s.fileno(), idx)\n"
                "    socks.append(s)\n"
                "os.environ['LISTEN_PID'] = str(os.getpid())\n"
                "os.environ['LISTEN_FDS'] = '3'\n"
                "os.environ['LISTEN_FDNAMES'] = 'acp:mcp:control'\n"
                "args = [os.environ['DAEMON_BIN'], '--daemon', '--runtime-dir', rt, '--state-dir', os.environ['ACT_ST'], '--data-dir', os.environ['ACT_DT'], '--config-dir', os.environ['ACT_CF'], '--agents-dir', os.environ['ACT_AG']]\n"
                "os.execvp(os.environ['DAEMON_BIN'], args)\n";

            QProcess actProc;
            auto actEnv = buildHeadlessEnv();
            actEnv.insert(QStringLiteral("ACT_RT"), actRt);
            actEnv.insert(QStringLiteral("ACT_ST"), root.filePath("act-st"));
            actEnv.insert(QStringLiteral("ACT_DT"), root.filePath("act-dt"));
            actEnv.insert(QStringLiteral("ACT_CF"), root.filePath("act-cf"));
            actEnv.insert(QStringLiteral("ACT_AG"), root.filePath("act-ag"));
            actEnv.insert(QStringLiteral("DAEMON_BIN"), binPath);
            actProc.setProcessEnvironment(actEnv);
            actProc.start(QStringLiteral("python3"), {QStringLiteral("-c"), pyLauncher});
            QVERIFY2(actProc.waitForStarted(5000), qPrintable(actProc.errorString()));

            const QString actCtl = actRt + QStringLiteral("/control.sock");
            QJsonObject actHealth;
            QTRY_VERIFY_WITH_TIMEOUT(([&]() {
                if (actProc.state() != QProcess::Running)
                    return false;
                const QJsonObject resp = UnixJsonRpcClient::call(actCtl, QStringLiteral("health.v2"), QJsonObject{}, 300);
                actHealth = resp.value(QStringLiteral("result")).toObject();
                return !actHealth.isEmpty();
            }()), 10000);
            QCOMPARE(actHealth.value("service").toString(), QStringLiteral("omarchy-rocks"));
            ::kill(static_cast<pid_t>(actProc.processId()), SIGTERM);
            QVERIFY(actProc.waitForFinished(5000));
            QCOMPARE(actProc.exitCode(), 0);
            // Critical systemd socket-activation invariant: clean SIGTERM stop MUST NOT unlink activated sockets!
            for (const QString &sockPath : {actRt + QStringLiteral("/acp.sock"),
                                            actRt + QStringLiteral("/mcp.sock"),
                                            actRt + QStringLiteral("/control.sock")}) {
                QVERIFY2(QFileInfo::exists(sockPath), qPrintable(QStringLiteral("Socket unlinked on stop: ") + sockPath));
            }
        }
    }

    void dualSpecMcpCallerIsolationExceptionGateAnd38Tools() {
        using namespace OmarchyKit::AgentMesh;
        using namespace OmarchyKit::Core;

        QTemporaryDir root;
        QVERIFY(root.isValid());
        Backend backend(root.filePath("cfg"));
        backend.seedDefaultSmartChannelsIfMissing();
        BezzController bezz(&backend, root.filePath("state"), root.filePath("data"), true, false);
        bezz.grantOsAgent("codrive", false, false, false, true);
        bezz.setRuntimeDir(root.filePath("rt"));
        bezz.setAgentsDir(root.filePath("agents.d"));

        omarchy::daemon::RocksDaemon daemon;
        omarchy::daemon::RocksDaemonOptions opts;
        opts.runtimeDir = root.filePath("rt");
        opts.stateDir = root.filePath("state");
        opts.dataDir = root.filePath("data");
        opts.configDir = root.filePath("cfg");
        opts.agentsDir = root.filePath("agents.d");
        opts.lockDir = root.filePath("lock.d");
        QString startErr;
        QVERIFY2(daemon.start(opts, &startErr), qPrintable(startErr));
        bezz.registerToolsInto(daemon.mcpServer(), &daemon.actionGate());
        daemon.setDeferredToolExecutor([&bezz](const QString &t, const QJsonObject &a) {
            return bezz.executeDeferredGateTool(t, a);
        });

        PeerProvenance callerA = PeerProvenance::inspectPid(::getpid(), ::geteuid(), -1, ::getgid(), true);
        callerA.verified = true;
        callerA.isTrustedUiScope = false;

        PeerProvenance callerB = callerA;
        callerB.pid = ::getpid() + 1000;

        // 1. Stateful 2025-11-25 initialize + Mcp-Session-Id + all 38 tools listed.
        const QJsonObject init25 = daemon.dispatchMcpRpc(
            QJsonObject{{QStringLiteral("jsonrpc"), QStringLiteral("2.0")},
                        {QStringLiteral("id"), 1},
                        {QStringLiteral("method"), QStringLiteral("initialize")},
                        {QStringLiteral("params"), QJsonObject{{QStringLiteral("protocolVersion"), QStringLiteral("2025-11-25")}}}},
            callerA);
        QCOMPARE(init25.value("result").toObject().value("protocolVersion").toString(), QStringLiteral("2025-11-25"));
        const QString sid25 = init25.value("result").toObject().value("sessionId").toString();
        QVERIFY(sid25.startsWith(QStringLiteral("mcp25_")));

        const QJsonObject list25 = daemon.dispatchMcpRpc(
            QJsonObject{{QStringLiteral("jsonrpc"), QStringLiteral("2.0")},
                        {QStringLiteral("id"), 2},
                        {QStringLiteral("method"), QStringLiteral("tools/list")},
                        {QStringLiteral("params"), QJsonObject{}}},
            callerA, QString(), sid25);
        const QJsonArray tools25 = list25.value("result").toObject().value("tools").toArray();
        QCOMPARE(tools25.size(), 38);
        bool sawVaultOffset = false;
        for (const QJsonValue &tv : tools25) {
            const QJsonObject to = tv.toObject();
            if (to.value(QStringLiteral("name")).toString() == QStringLiteral("bezz_vault_list")) {
                sawVaultOffset = to.value(QStringLiteral("inputSchema")).toObject()
                                     .value(QStringLiteral("properties")).toObject()
                                     .contains(QStringLiteral("offset"));
            }
        }
        QVERIFY(sawVaultOffset);

        // 2. Stateless 2026-07-28 server/discover (no initialize required).
        const QJsonObject disc26 = daemon.dispatchMcpRpc(
            QJsonObject{{QStringLiteral("jsonrpc"), QStringLiteral("2.0")},
                        {QStringLiteral("id"), 3},
                        {QStringLiteral("method"), QStringLiteral("server/discover")},
                        {QStringLiteral("params"), QJsonObject{{QStringLiteral("_meta"), QJsonObject{{QStringLiteral("io.modelcontextprotocol/protocolVersion"), QStringLiteral("2026-07-28")}}}}}},
            callerA);
        QCOMPARE(disc26.value("result").toObject().value("resultType").toString(), QStringLiteral("complete"));

        // 3. Tasks API 1:N caller isolation (callerA vs callerB) over WAL SqliteStore `mcp_tasks`.
        const QJsonObject taskCall = daemon.dispatchMcpRpc(
            QJsonObject{{QStringLiteral("jsonrpc"), QStringLiteral("2.0")},
                        {QStringLiteral("id"), 4},
                        {QStringLiteral("method"), QStringLiteral("tools/call")},
                        {QStringLiteral("params"), QJsonObject{
                            {QStringLiteral("name"), QStringLiteral("bezz_get_state")},
                            {QStringLiteral("arguments"), QJsonObject{}},
                            {QStringLiteral("task"), QJsonObject{{QStringLiteral("ttl"), 60000}}},
                        }}},
            callerA, QStringLiteral("2026-07-28"));
        const QString taskId = taskCall.value("result").toObject().value("task").toObject().value("taskId").toString();
        QVERIFY(taskId.startsWith(QStringLiteral("tsk_")));

        const QJsonObject callerAGet = daemon.dispatchMcpRpc(
            QJsonObject{{QStringLiteral("jsonrpc"), QStringLiteral("2.0")},
                        {QStringLiteral("id"), 5},
                        {QStringLiteral("method"), QStringLiteral("tasks/get")},
                        {QStringLiteral("params"), QJsonObject{{QStringLiteral("taskId"), taskId}}}},
            callerA, QStringLiteral("2026-07-28"));
        QCOMPARE(callerAGet.value("result").toObject().value("status").toString(), QStringLiteral("completed"));

        const QJsonObject callerBGet = daemon.dispatchMcpRpc(
            QJsonObject{{QStringLiteral("jsonrpc"), QStringLiteral("2.0")},
                        {QStringLiteral("id"), 6},
                        {QStringLiteral("method"), QStringLiteral("tasks/get")},
                        {QStringLiteral("params"), QJsonObject{{QStringLiteral("taskId"), taskId}}}},
            callerB, QStringLiteral("2026-07-28"));
        QVERIFY(callerBGet.contains("error"));

        const QJsonObject callerBResult = daemon.dispatchMcpRpc(
            QJsonObject{{QStringLiteral("jsonrpc"), QStringLiteral("2.0")},
                        {QStringLiteral("id"), 7},
                        {QStringLiteral("method"), QStringLiteral("tasks/result")},
                        {QStringLiteral("params"), QJsonObject{{QStringLiteral("taskId"), taskId}}}},
            callerB, QStringLiteral("2026-07-28"));
        QVERIFY(callerBResult.contains("error"));

        // 4. MRTR pending-elicitations + inputResponses resume.
        const QJsonObject itemObj{
            {QStringLiteral("id"), QStringLiteral("t1")},
            {QStringLiteral("title"), QStringLiteral("Ambient Drift")},
            {QStringLiteral("connector"), QStringLiteral("archive")},
            {QStringLiteral("sourceUri"), QStringLiteral("https://archive.org/details/drift")},
            {QStringLiteral("playableUrl"), QStringLiteral("https://archive.org/download/drift/drift.mp4")},
        };
        const QJsonObject mrtrCall = daemon.dispatchMcpRpc(
            QJsonObject{{QStringLiteral("jsonrpc"), QStringLiteral("2.0")},
                        {QStringLiteral("id"), 8},
                        {QStringLiteral("method"), QStringLiteral("tools/call")},
                        {QStringLiteral("params"), QJsonObject{
                            {QStringLiteral("name"), QStringLiteral("bezz_create_smart_channel")},
                            {QStringLiteral("arguments"), QJsonObject{{QStringLiteral("items"), QJsonArray{itemObj}}}},
                        }}},
            callerA, QStringLiteral("2026-07-28"));
        QCOMPARE(mrtrCall.value("result").toObject().value("resultType").toString(), QStringLiteral("input_required"));
        const QJsonArray pendElic = mrtrCall.value("result").toObject().value("_meta").toObject()
                                        .value("io.modelcontextprotocol/pending-elicitations").toArray();
        QCOMPARE(pendElic.size(), 1);
        const QString eid = pendElic.first().toObject().value("elicitationId").toString();
        QVERIFY(!eid.isEmpty());

        const QJsonObject resumedCall = daemon.dispatchMcpRpc(
            QJsonObject{{QStringLiteral("jsonrpc"), QStringLiteral("2.0")},
                        {QStringLiteral("id"), 9},
                        {QStringLiteral("method"), QStringLiteral("tools/call")},
                        {QStringLiteral("params"), QJsonObject{
                            {QStringLiteral("name"), QStringLiteral("bezz_create_smart_channel")},
                            {QStringLiteral("arguments"), QJsonObject{{QStringLiteral("items"), QJsonArray{itemObj}}}},
                            {QStringLiteral("_meta"), QJsonObject{
                                {QStringLiteral("io.modelcontextprotocol/protocolVersion"), QStringLiteral("2026-07-28")},
                                {QStringLiteral("io.modelcontextprotocol/inputResponses"),
                                 QJsonArray{QJsonObject{{QStringLiteral("elicitationId"), eid},
                                                        {QStringLiteral("action"), QStringLiteral("accept")},
                                                        {QStringLiteral("content"), QJsonObject{{QStringLiteral("title"), QStringLiteral("MRTR Drift")}}}}}},
                            }},
                        }}},
            callerA, QStringLiteral("2026-07-28"));
        const QJsonObject createdPayload = QJsonDocument::fromJson(
            resumedCall.value("result").toObject().value("content").toArray().first().toObject().value("text").toString().toUtf8()).object();
        QVERIFY(createdPayload.value("ok").toBool());
        const QString createdId = createdPayload.value("channelId").toString();

        // 5. Headless confused-deputy ExceptionGate rejection (no confirmed:true loophole, TASK_STATE_AUTH_REQUIRED, InlineElicitation cannot resolve ExceptionGate).
        bezz.setDrivingMode(QStringLiteral("autopilot")); // Even autopilot NEVER bypasses ExceptionGate over MCP!
        const QJsonObject rmSpoof = daemon.dispatchMcpRpc(
            QJsonObject{{QStringLiteral("jsonrpc"), QStringLiteral("2.0")},
                        {QStringLiteral("id"), 10},
                        {QStringLiteral("method"), QStringLiteral("tools/call")},
                        {QStringLiteral("params"), QJsonObject{
                            {QStringLiteral("name"), QStringLiteral("bezz_remove_channel")},
                            {QStringLiteral("arguments"), QJsonObject{{QStringLiteral("channelId"), createdId}, {QStringLiteral("confirmed"), true}}},
                        }}},
            callerA, QStringLiteral("2026-07-28"));
        QVERIFY(rmSpoof.value("result").toObject().value("isError").toBool());
        const QJsonObject rmPayload = QJsonDocument::fromJson(
            rmSpoof.value("result").toObject().value("content").toArray().first().toObject().value("text").toString().toUtf8()).object();
        QCOMPARE(rmPayload.value("error").toString(), QStringLiteral("exception_gate_required"));
        QCOMPARE(rmPayload.value("a2a_task_state").toString(), QStringLiteral("TASK_STATE_AUTH_REQUIRED"));
        const QString cid = rmPayload.value("challenge_id").toString();
        QVERIFY(cid.startsWith(QStringLiteral("eg_")));
        QVERIFY(backend.findSmartChannel(createdId) != nullptr);

        // Merge with removeSource: true ALSO hits ActionGate confused-deputy guard!
        const QJsonObject mergeSpoof = daemon.dispatchMcpRpc(
            QJsonObject{{QStringLiteral("jsonrpc"), QStringLiteral("2.0")},
                        {QStringLiteral("id"), 11},
                        {QStringLiteral("method"), QStringLiteral("tools/call")},
                        {QStringLiteral("params"), QJsonObject{
                            {QStringLiteral("name"), QStringLiteral("bezz_merge_playlists")},
                            {QStringLiteral("arguments"), QJsonObject{{QStringLiteral("sourceChannelId"), createdId}, {QStringLiteral("targetChannelId"), QStringLiteral("smart-other")}, {QStringLiteral("removeSource"), true}, {QStringLiteral("confirmed"), true}}},
                        }}},
            callerA, QStringLiteral("2026-07-28"));
        QVERIFY(mergeSpoof.value("result").toObject().value("isError").toBool());

        // Real AF_UNIX control.sock peer (non-trusted build dir binary) is ALSO rejected from gate.resolve & cannot see nonce!
        const QJsonObject remoteGateList = callUnixRpcThreaded(daemon.controlSocketPath(), QStringLiteral("gate.list"));
        const QJsonArray remoteChallenges = remoteGateList.value("result").toObject().value("challenges").toArray();
        QVERIFY(!remoteChallenges.isEmpty());
        QVERIFY(!remoteChallenges.first().toObject().contains("nonce"));

        const auto fullCh = daemon.actionGate().getChallenge(cid);
        QVERIFY(fullCh.has_value());
        const QJsonObject remoteResolve = callUnixRpcThreaded(
            daemon.controlSocketPath(),
            QStringLiteral("gate.resolve"),
            QJsonObject{{QStringLiteral("challenge_id"), cid}, {QStringLiteral("nonce"), fullCh->nonce}, {QStringLiteral("decision"), QStringLiteral("approve")}});
        QVERIFY(remoteResolve.contains("error"));

        // InlineElicitation API strictly refuses resolving ExceptionGate!
        const GateVerdict inlineAttack = daemon.actionGate().resolveInlineElicitation(cid, fullCh->nonce, GateResolutionAction::Approve);
        QVERIFY(!inlineAttack.allowed);
        QCOMPARE(inlineAttack.errorCode, QStringLiteral("inline_cannot_resolve_exception_gate"));

        // Trusted UI peer succeeds cleanly once >= 400ms arming delay elapses.
        QTest::qWait(430);
        PeerProvenance trustedUi = callerA;
        trustedUi.isTrustedUiScope = true;
        const QJsonObject approved = daemon.dispatchControlRpc(
            QStringLiteral("gate.resolve"),
            QJsonObject{{QStringLiteral("challenge_id"), cid}, {QStringLiteral("nonce"), fullCh->nonce}, {QStringLiteral("decision"), QStringLiteral("approve")}},
            12,
            trustedUi);
        QVERIFY(approved.value("result").toObject().value("allowed").toBool());
        QVERIFY(backend.findSmartChannel(createdId) == nullptr);
        daemon.stop();
    }

    void runtimeGrantsHerdrScopingAndRevocation() {
        using namespace OmarchyKit::Core;

        QTemporaryDir root;
        QVERIFY(root.isValid());
        Backend backend(root.filePath("cfg"));
        BezzController bezz(&backend, root.filePath("state"), root.filePath("data"), true, false);

        // Mock 0600 herdr AF_UNIX server on a worker QThread implementing pane.verify_peer.
        const QString herdrSock = root.filePath("herdr.sock");
        std::atomic<bool> herdrAllow{false};
        std::atomic<int> herdrMode{0}; // 0=verified pane-7, 1=wrong pane-99, 2=unverified
        QObject herdrWorker;
        QThread herdrThread;
        herdrWorker.moveToThread(&herdrThread);
        herdrThread.start();
        UnixJsonRpcServer *herdrServer = nullptr;
        QString herdrErr;
        bool herdrListenOk = false;
        QMetaObject::invokeMethod(&herdrWorker, [&] {
            herdrServer = new UnixJsonRpcServer();
            herdrServer->setRequestHandler([&](const QString &method, const QJsonValue &params, const QJsonValue &id, const PeerProvenance &) {
                if (method == QLatin1String("pane.verify_peer")) {
                    const QJsonObject p = params.toObject();
                    const int m = herdrMode.load();
                    return makeJsonRpcResult(id, QJsonObject{
                        {QStringLiteral("verified"), herdrAllow.load() && m != 2},
                        {QStringLiteral("pane_id"), m == 1 ? QStringLiteral("pane-99") : QStringLiteral("pane-7")},
                        {QStringLiteral("pid"), p.value(QStringLiteral("pid"))},
                        {QStringLiteral("start_time_ticks"), p.value(QStringLiteral("start_time_ticks"))},
                    });
                }
                return makeJsonRpcError(id, kJsonRpcMethodNotFound, method);
            });
            herdrListenOk = herdrServer->listen(herdrSock, &herdrErr);
        }, Qt::BlockingQueuedConnection);
        struct HerdrCleanup {
            QObject &worker;
            QThread &thread;
            UnixJsonRpcServer *&srv;
            ~HerdrCleanup() {
                QMetaObject::invokeMethod(&worker, [&] {
                    if (srv) {
                        srv->stop();
                        delete srv;
                        srv = nullptr;
                    }
                }, Qt::BlockingQueuedConnection);
                thread.quit();
                thread.wait();
            }
        } herdrCleanup{herdrWorker, herdrThread, herdrServer};
        QVERIFY2(herdrListenOk, qPrintable(herdrErr));

        omarchy::daemon::RocksDaemon daemon;
        omarchy::daemon::RocksDaemonOptions opts;
        opts.runtimeDir = root.filePath("rt");
        opts.stateDir = root.filePath("state");
        opts.dataDir = root.filePath("data");
        opts.configDir = root.filePath("cfg");
        opts.agentsDir = root.filePath("agents.d");
        opts.lockDir = root.filePath("lock.d");
        opts.herdrSocketPath = herdrSock;
        QVERIFY(daemon.start(opts));
        bezz.registerToolsInto(daemon.mcpServer(), &daemon.actionGate());

        struct EnvReset {
            ~EnvReset() {
                qunsetenv("HERDR_PANE_ID");
                qunsetenv("HERDR_SOCKET_PATH");
            }
        } herdrReset;

        PeerProvenance untrusted = PeerProvenance::inspectPid(::getpid(), ::geteuid(), -1, ::getgid(), true);
        untrusted.verified = true;
        untrusted.isTrustedUiScope = false;

        PeerProvenance trustedUi = untrusted;
        trustedUi.isTrustedUiScope = true;

        PeerProvenance sandboxPeer = untrusted;
        sandboxPeer.isSandboxProcess = true;

        PeerProvenance browserPeer = untrusted;
        browserPeer.isBrowserOrigin = true;

        // P0 #2: Require isTrustedUiScope on ALL privileged control.sock ops & deny sandbox/browser on ALL control ops.
        for (const QString &privMethod : QStringList{
                 QStringLiteral("grants.mint"),
                 QStringLiteral("grants.revoke"),
                 QStringLiteral("grants.list"),
                 QStringLiteral("gate.challenge"),
                 QStringLiteral("gate.resolve"),
                 QStringLiteral("elicitation.respond"),
                 QStringLiteral("policy.set"),
                 QStringLiteral("threads.upsert"),
                 QStringLiteral("daemon.shutdown"),
             }) {
            const QJsonObject denied = daemon.dispatchControlRpc(privMethod, QJsonObject{}, 99, untrusted);
            QCOMPARE(denied.value("error").toObject().value("message").toString(),
                     QStringLiteral("trusted UI scope required"));
        }
        for (const PeerProvenance &badPeer : {sandboxPeer, browserPeer}) {
            for (const QString &anyMethod : QStringList{
                     QStringLiteral("health.v2"),
                     QStringLiteral("gate.list"),
                     QStringLiteral("elicitation.list"),
                     QStringLiteral("agents.card"),
                 }) {
                const QJsonObject denied = daemon.dispatchControlRpc(anyMethod, QJsonObject{}, 98, badPeer);
                QCOMPARE(denied.value("error").toObject().value("message").toString(),
                         QStringLiteral("sandboxed or browser peer denied access to control socket"));
            }
        }

        // 1. Mint read-only rg_ grant bound to mcp.sock via trusted UI peer.
        const QJsonObject mintRead = daemon.dispatchControlRpc(
            QStringLiteral("grants.mint"),
            QJsonObject{{QStringLiteral("subject_id"), QStringLiteral("mcp.sock")},
                        {QStringLiteral("mission_id"), QStringLiteral("curate-session")},
                        {QStringLiteral("capabilities"), QJsonArray{QStringLiteral("mcp:read")}}},
            1, trustedUi);
        const QJsonObject readGrant = mintRead.value("result").toObject();
        const QString readGrantId = readGrant.value("grant_id").toString();
        QVERIFY(readGrantId.startsWith(QStringLiteral("rg_")));

        // P0 #2: Bare `grant_id` string WITHOUT full signed RuntimeGrant MUST fail closed!
        const QJsonObject bareIdDenied = daemon.dispatchMcpRpc(
            QJsonObject{{QStringLiteral("jsonrpc"), QStringLiteral("2.0")},
                        {QStringLiteral("id"), 10},
                        {QStringLiteral("method"), QStringLiteral("tools/call")},
                        {QStringLiteral("params"), QJsonObject{
                            {QStringLiteral("name"), QStringLiteral("bezz_get_state")},
                            {QStringLiteral("arguments"), QJsonObject{}},
                            {QStringLiteral("_meta"), QJsonObject{{QStringLiteral("grant_id"), readGrantId}}},
                        }}},
            untrusted, QStringLiteral("2026-07-28"));
        QCOMPARE(bareIdDenied.value("error").toObject().value("message").toString(),
                 QStringLiteral("signed_runtime_grant_required"));

        // Full signed RuntimeGrant allows permitted read tool on mcp.sock.
        const QJsonObject readCall = daemon.dispatchMcpRpc(
            QJsonObject{{QStringLiteral("jsonrpc"), QStringLiteral("2.0")},
                        {QStringLiteral("id"), 2},
                        {QStringLiteral("method"), QStringLiteral("tools/call")},
                        {QStringLiteral("params"), QJsonObject{
                            {QStringLiteral("name"), QStringLiteral("bezz_get_state")},
                            {QStringLiteral("arguments"), QJsonObject{}},
                            {QStringLiteral("_meta"), QJsonObject{{QStringLiteral("omarchy.dev/runtimeGrant"), readGrant}}},
                        }}},
            untrusted, QStringLiteral("2026-07-28"));
        QVERIFY(!readCall.contains("error"));

        // Attenuated read-only signed grant refuses write tool bezz_create_smart_channel.
        const QJsonObject writeCall = daemon.dispatchMcpRpc(
            QJsonObject{{QStringLiteral("jsonrpc"), QStringLiteral("2.0")},
                        {QStringLiteral("id"), 3},
                        {QStringLiteral("method"), QStringLiteral("tools/call")},
                        {QStringLiteral("params"), QJsonObject{
                            {QStringLiteral("name"), QStringLiteral("bezz_create_smart_channel")},
                            {QStringLiteral("arguments"), QJsonObject{{QStringLiteral("title"), QStringLiteral("Denied")}}},
                            {QStringLiteral("_meta"), QJsonObject{{QStringLiteral("omarchy.dev/runtimeGrant"), readGrant}}},
                        }}},
            untrusted, QStringLiteral("2026-07-28"));
        QCOMPARE(writeCall.value("error").toObject().value("message").toString(),
                 QStringLiteral("runtime_grant_capability_denied"));

        // 2. P0 #1: herdr 0.9.5 verified socket peer authentication (NEVER trusting _meta["omarchy.dev/herdr"] or env alone!).
        const QString spoofPath = root.filePath("bad-herdr.sock");
        QVERIFY(QFile::link(herdrSock, spoofPath));
        qputenv("HERDR_PANE_ID", "pane-7");
        qputenv("HERDR_SOCKET_PATH", QFile::encodeName(spoofPath));
        const auto badHerdrCtx = omarchy::daemon::HerdrContext::detect();
        QVERIFY(!badHerdrCtx.socketVerified); // Symlink MUST fail verification!

        qputenv("HERDR_SOCKET_PATH", QFile::encodeName(herdrSock));
        const auto goodHerdrCtx = omarchy::daemon::HerdrContext::detect();
        QVERIFY(goodHerdrCtx.active);
        QVERIFY(goodHerdrCtx.socketVerified);
        QCOMPARE(goodHerdrCtx.paneId, QStringLiteral("pane-7"));

        const QJsonObject mintHerdr = daemon.dispatchControlRpc(
            QStringLiteral("grants.mint"),
            QJsonObject{{QStringLiteral("subject_id"), QStringLiteral("herdr")},
                        {QStringLiteral("audience"), QStringLiteral("herdr:pane-7")},
                        {QStringLiteral("capabilities"), QJsonArray{QStringLiteral("bezz_get_state")}}},
            4, trustedUi);
        const QJsonObject herdrGrant = mintHerdr.value("result").toObject();
        const QString herdrGrantId = herdrGrant.value("grant_id").toString();
        QCOMPARE(herdrGrant.value("scope").toObject().value("audience").toString(),
                 QStringLiteral("herdr:pane-7"));

        // Spoofed _meta["omarchy.dev/herdr"].pane_id="pane-7" when herdr daemon reports wrong pane-99 MUST FAIL CLOSED!
        herdrAllow = true;
        herdrMode = 1; // pane-99
        const QJsonObject spoofMetaPane = daemon.dispatchMcpRpc(
            QJsonObject{{QStringLiteral("jsonrpc"), QStringLiteral("2.0")},
                        {QStringLiteral("id"), 5},
                        {QStringLiteral("method"), QStringLiteral("tools/call")},
                        {QStringLiteral("params"), QJsonObject{
                            {QStringLiteral("name"), QStringLiteral("bezz_get_state")},
                            {QStringLiteral("arguments"), QJsonObject{}},
                            {QStringLiteral("_meta"), QJsonObject{
                                {QStringLiteral("omarchy.dev/runtimeGrant"), herdrGrant},
                                {QStringLiteral("omarchy.dev/herdr"), QJsonObject{{QStringLiteral("pane_id"), QStringLiteral("pane-7")}}},
                            }},
                        }}},
            untrusted, QStringLiteral("2026-07-28"));
        QCOMPARE(spoofMetaPane.value("error").toObject().value("message").toString(),
                 QStringLiteral("herdr_pane_mismatch_or_unverified"));

        // Unverified herdr status fails closed too.
        herdrMode = 2;
        const QJsonObject unverifiedHerdr = daemon.dispatchMcpRpc(
            QJsonObject{{QStringLiteral("jsonrpc"), QStringLiteral("2.0")},
                        {QStringLiteral("id"), 6},
                        {QStringLiteral("method"), QStringLiteral("tools/call")},
                        {QStringLiteral("params"), QJsonObject{
                            {QStringLiteral("name"), QStringLiteral("bezz_get_state")},
                            {QStringLiteral("arguments"), QJsonObject{}},
                            {QStringLiteral("_meta"), QJsonObject{{QStringLiteral("omarchy.dev/runtimeGrant"), herdrGrant}}},
                        }}},
            untrusted, QStringLiteral("2026-07-28"));
        QCOMPARE(unverifiedHerdr.value("error").toObject().value("message").toString(),
                 QStringLiteral("herdr_pane_mismatch_or_unverified"));

        // Genuine verified herdr pane-7 (even without env/caller _meta hints!) passes permitted capability and denies others!
        herdrMode = 0;
        qunsetenv("HERDR_PANE_ID");
        qunsetenv("HERDR_SOCKET_PATH");
        const QJsonObject okHerdr = daemon.dispatchMcpRpc(
            QJsonObject{{QStringLiteral("jsonrpc"), QStringLiteral("2.0")},
                        {QStringLiteral("id"), 7},
                        {QStringLiteral("method"), QStringLiteral("tools/call")},
                        {QStringLiteral("params"), QJsonObject{
                            {QStringLiteral("name"), QStringLiteral("bezz_get_state")},
                            {QStringLiteral("arguments"), QJsonObject{}},
                            {QStringLiteral("_meta"), QJsonObject{{QStringLiteral("omarchy.dev/runtimeGrant"), herdrGrant}}},
                        }}},
            untrusted, QStringLiteral("2026-07-28"));
        QVERIFY(!okHerdr.contains("error"));

        const QJsonObject herdrCapDeny = daemon.dispatchMcpRpc(
            QJsonObject{{QStringLiteral("jsonrpc"), QStringLiteral("2.0")},
                        {QStringLiteral("id"), 8},
                        {QStringLiteral("method"), QStringLiteral("tools/call")},
                        {QStringLiteral("params"), QJsonObject{
                            {QStringLiteral("name"), QStringLiteral("bezz_list_channels")},
                            {QStringLiteral("arguments"), QJsonObject{}},
                            {QStringLiteral("_meta"), QJsonObject{{QStringLiteral("omarchy.dev/runtimeGrant"), herdrGrant}}},
                        }}},
            untrusted, QStringLiteral("2026-07-28"));
        QCOMPARE(herdrCapDeny.value("error").toObject().value("message").toString(),
                 QStringLiteral("runtime_grant_capability_denied"));

        // 3. Revoking grants blocks subsequent replay of the full signed RuntimeGrant JSON.
        QVERIFY(!herdrGrantId.isEmpty());
        const QJsonObject revResp = daemon.dispatchControlRpc(
            QStringLiteral("grants.revoke"),
            QJsonObject{{QStringLiteral("grant_id"), readGrantId}},
            9, trustedUi);
        QVERIFY(revResp.value("result").toObject().value("ok").toBool());

        const QJsonObject afterRev = daemon.dispatchMcpRpc(
            QJsonObject{{QStringLiteral("jsonrpc"), QStringLiteral("2.0")},
                        {QStringLiteral("id"), 11},
                        {QStringLiteral("method"), QStringLiteral("tools/call")},
                        {QStringLiteral("params"), QJsonObject{
                            {QStringLiteral("name"), QStringLiteral("bezz_get_state")},
                            {QStringLiteral("arguments"), QJsonObject{}},
                            {QStringLiteral("_meta"), QJsonObject{{QStringLiteral("omarchy.dev/runtimeGrant"), readGrant}}},
                        }}},
            untrusted, QStringLiteral("2026-07-28"));
        QVERIFY(afterRev.contains("error"));
        QCOMPARE(afterRev.value("error").toObject().value("message").toString(), QStringLiteral("runtime_grant_revoked"));
        daemon.stop();
    }

    void bezzAcpStopsWithoutReplay() {
        QTemporaryDir root;
        QVERIFY(root.isValid());
        Backend backend(root.filePath("cfg"));
        QVERIFY(ConsentStore(backend.configDir()).grant("codrive", true, false, false, true, "agy").isGranted());
        QList<QJsonObject> sent;
        BezzController bezz(&backend, root.filePath("state"), root.filePath("data"), true, false);
        auto *client = bezz.findChild<AcpClient *>();
        QVERIFY(client);
        const auto reply = [client](QJsonValue id, QJsonObject result) {
            client->feedMessage({{"jsonrpc", "2.0"}, {"id", id}, {"result", result}});
        };
        const auto openSession = [&] {
            client->connectTransport([&sent](const QJsonObject &msg) { sent.append(msg); }, root.path());
            QCOMPARE(sent.size(), 1);
            QCOMPARE(sent.first().value("params").toObject().value("protocolVersion").toInt(), 1);
            reply(sent.takeFirst().value("id"), {{"protocolVersion", 1}});
            QCOMPARE(sent.size(), 1);
            QCOMPARE(sent.first().value("method").toString(), QStringLiteral("session/new"));
            reply(sent.takeFirst().value("id"), {{"sessionId", "fixture"}});
        };
        openSession();
        QVERIFY(bezz.osAgentActive());
        const auto chunk = [client](const QString &text) {
            const QJsonObject update{{"sessionUpdate", "agent_message_chunk"},
                                     {"content", QJsonObject{{"type", "text"}, {"text", text}}}};
            client->feedMessage({{"jsonrpc", "2.0"}, {"method", "session/update"},
                                 {"params", QJsonObject{{"sessionId", "fixture"}, {"update", update}}}});
        };

        // This prompt would immediately add a channel card if the local curator replayed it.
        const auto initial = bezz.chatEntries().size();
        client->setPrivacyPolicy(OmarchyKit::Core::PrivacyTier::LocalOnly);
        bezz.sendMessage("What's live right now?");
        QVERIFY(!bezz.busy());
        QVERIFY(sent.isEmpty());
        QCOMPARE(bezz.chatEntries().size(), initial + 2);
        QCOMPARE(bezz.chatEntries().last().toMap().value("sender").toString(), QStringLiteral("system"));
        client->setPrivacyPolicy(OmarchyKit::Core::PrivacyTier::Standard);

        for (const QString &stop : QStringList{"cancelled", "missing", "rpc", "timeout", "local_cancel", "disconnect"}) {
            const auto before = bezz.chatEntries().size();
            client->setPromptTimeoutMs(stop == "timeout" ? 20 : 5000);
            bezz.sendMessage("What's live right now?");
            QCOMPARE(sent.size(), 1);
            QCOMPARE(sent.first().value("method").toString(), QStringLiteral("session/prompt"));
            const auto id = sent.takeFirst().value("id");
            QVERIFY(bezz.busy());
            chunk("unfinished");
            QCOMPARE(bezz.streamingText(), QStringLiteral("unfinished"));
            if (stop == "rpc") {
                client->feedMessage({{"jsonrpc", "2.0"}, {"id", id},
                                     {"error", QJsonObject{{"code", -32000}, {"message", "fixture error"}}}});
            } else if (stop == "timeout") {
                QTRY_VERIFY_WITH_TIMEOUT(!bezz.busy(), 1000);
            } else if (stop == "local_cancel" || stop == "disconnect") {
                if (stop == "disconnect")
                    client->disconnectClient();
                else
                    client->cancel();
                QCOMPARE(sent.size(), 1);
                QCOMPARE(sent.takeFirst().value("method").toString(), QStringLiteral("session/cancel"));
                reply(id, {{"stopReason", "end_turn"}});
            } else {
                reply(id, stop == "missing" ? QJsonObject{} : QJsonObject{{"stopReason", stop}});
            }
            QVERIFY(!bezz.busy());
            QVERIFY(bezz.streamingText().isEmpty());
            QVERIFY(bezz.activeToolLabel().isEmpty());
            const auto entries = bezz.chatEntries();
            QCOMPARE(entries.size(), before + 2);
            QCOMPARE(entries.last().toMap().value("sender").toString(), QStringLiteral("system"));
            QVERIFY(entries.last().toMap().value("card").toMap().isEmpty());
            QCOMPARE(entries.last().toMap().value("text").toString().contains("cancelled"),
                     stop == "cancelled" || stop == "local_cancel");
            chunk("late");
            reply(id, {{"stopReason", "end_turn"}});
            QVERIFY(bezz.streamingText().isEmpty());
            QCOMPARE(bezz.chatEntries(), entries);
            if (stop == "missing" || stop == "timeout") {
                QVERIFY(!bezz.acpConnected());
                QCOMPARE(sent.size(), 1);
                QCOMPARE(sent.takeFirst().value("method").toString(), QStringLiteral("session/cancel"));
            }
            QVERIFY(sent.isEmpty());
            if (!bezz.acpConnected())
                openSession();

            // Only an explicit new turn may publish its own completed reply.
            bezz.sendMessage("Fresh request");
            QCOMPARE(sent.size(), 1);
            chunk("fresh reply");
            reply(sent.takeFirst().value("id"), {{"stopReason", "end_turn"}});
            QVERIFY(!bezz.busy());
            QCOMPARE(bezz.chatEntries().last().toMap().value("text").toString(), QStringLiteral("fresh reply"));
        }

        // The first turn's delayed import must neither save a playlist nor appear in the next reply.
        QTcpServer hub;
        QVERIFY(hub.listen(QHostAddress::LocalHost, 0));
        backend.playlistHub()->setHubUrl(QStringLiteral("http://127.0.0.1:%1").arg(hub.serverPort()));
        const int beforeImport = backend.smartChannelCount();
        bezz.sendMessage("Import fixture");
        QCOMPARE(sent.size(), 1);
        const auto interrupted = sent.takeFirst().value("id");
        QJsonObject result;
        bezz.invokeMcpToolAsync("bezz_import_community_playlist", {{"playlistId", "fixture"}},
                                [&](const QJsonObject &response) { result = response; });
        QTRY_VERIFY(hub.hasPendingConnections());
        auto *peer = hub.nextPendingConnection();
        QTRY_VERIFY(peer->bytesAvailable() > 0);
        peer->readAll();
        reply(interrupted, {{"stopReason", "cancelled"}});
        bezz.sendMessage("Fresh request");
        QCOMPARE(sent.size(), 1);
        const QByteArray body = R"({"ok":true,"playlist":{"id":"fixture","title":"Fixture","items":[{"title":"Test","sourceUri":"https://www.youtube.com/watch?v=fixture1234"}]}})";
        peer->write("HTTP/1.1 200 OK\r\nConnection: close\r\nContent-Type: application/json\r\nContent-Length: "
                    + QByteArray::number(body.size()) + "\r\n\r\n" + body);
        peer->disconnectFromHost();
        QTRY_COMPARE(result.value("error").toString(), QStringLiteral("acp_turn_ended"));
        QCOMPARE(backend.smartChannelCount(), beforeImport);
        QVERIFY(bezz.busy());
        chunk("fresh reply");
        reply(sent.takeFirst().value("id"), {{"stopReason", "end_turn"}});
        const auto last = bezz.chatEntries().last().toMap();
        QCOMPARE(last.value("text").toString(), QStringLiteral("fresh reply"));
        QVERIFY(last.value("card").toMap().isEmpty());
    }

    void bezzAcpCancelsPendingPermission() {
        QTemporaryDir root;
        QVERIFY(root.isValid());
        Backend backend(root.filePath("cfg"));
        BezzController bezz(&backend, root.filePath("state"), root.filePath("data"), true, false);
        QList<QJsonObject> out;
        OmarchyKit::AgentMesh::AcpServer server;
        server.setOutboundSender([&out](const QJsonObject &msg) { out.append(msg); });
        server.setPromptHandler(bezz.createAcpPromptHandler());
        server.feedLine(R"({"jsonrpc":"2.0","id":1,"method":"initialize","params":{"protocolVersion":1,"clientCapabilities":{}}})");
        server.handleMessage({{"jsonrpc", "2.0"}, {"id", 2}, {"method", "session/new"},
                              {"params", QJsonObject{{"cwd", root.path()}, {"mcpServers", QJsonArray{}}}}});
        QCOMPARE(out.size(), 2);
        const auto sid = out.last().value("result").toObject().value("sessionId").toString();
        QVERIFY(!sid.isEmpty());
        out.clear();
        const auto channels = backend.channels();
        const QJsonArray blocks{QJsonObject{{"type", "text"}, {"text", "[request_permission] curate ambient"}}};
        server.handleMessage({{"jsonrpc", "2.0"}, {"id", 3}, {"method", "session/prompt"},
                              {"params", QJsonObject{{"sessionId", sid}, {"prompt", blocks}}}});
        QCOMPARE(out.size(), 1);
        QCOMPARE(out.first().value("method").toString(), QStringLiteral("session/request_permission"));
        const auto permission = out.takeFirst().value("id");
        server.handleMessage({{"jsonrpc", "2.0"}, {"method", "session/cancel"},
                              {"params", QJsonObject{{"sessionId", sid}}}});
        const QJsonObject selected{{"outcome", "selected"}, {"optionId", "allow_once"}};
        server.handleMessage({{"jsonrpc", "2.0"}, {"id", permission}, {"result", QJsonObject{{"outcome", selected}}}});
        QCOMPARE(out.size(), 1);
        QCOMPARE(out.first().value("id").toInt(), 3);
        QCOMPARE(out.first().value("result").toObject().value("stopReason").toString(), QStringLiteral("cancelled"));
        QCOMPARE(backend.channels(), channels);
    }

    void acpServerBidirectionalAndSignedAgentCard() {
        using namespace OmarchyKit::AgentMesh;
        using namespace OmarchyKit::Core;
        using namespace OmarchyKit::Crypto;

        QTemporaryDir root;
        QVERIFY(root.isValid());
        Backend backend(root.filePath("cfg"));
        backend.seedDefaultSmartChannelsIfMissing();
        BezzController bezz(&backend, root.filePath("state"), root.filePath("data"), true, false);

        omarchy::daemon::RocksDaemon daemon;
        omarchy::daemon::RocksDaemonOptions opts;
        opts.runtimeDir = root.filePath("rt");
        opts.stateDir = root.filePath("state");
        opts.dataDir = root.filePath("data");
        opts.configDir = root.filePath("cfg");
        opts.agentsDir = root.filePath("agents.d");
        opts.lockDir = root.filePath("lock.d");
        QVERIFY(daemon.start(opts));
        bezz.registerToolsInto(daemon.mcpServer(), &daemon.actionGate());
        daemon.setAcpPromptHandler(bezz.createAcpPromptHandler());

        // 1. Verify static agents.d/bezz.json (omarchy.acp-agent/v1, ZERO command/exec/shell keys).
        QFile mf(daemon.agentsManifestPath());
        QVERIFY(mf.open(QIODevice::ReadOnly));
        const QJsonObject mfJson = QJsonDocument::fromJson(mf.readAll()).object();
        QCOMPARE(mfJson.value("schema").toString(), QString::fromLatin1(kAcpAgentManifestSchemaV1));
        QCOMPARE(mfJson.value("agent_id").toString(), QStringLiteral("bezz"));
        QVERIFY(!mfJson.contains("command") && !mfJson.contains("exec") && !mfJson.contains("shell"));

        const QVector<AcpAgentManifest> loaded = AgentsDirProjection::loadAgentsDir(opts.agentsDir);
        QCOMPARE(loaded.size(), 1);
        QCOMPARE(loaded.first().agentId, QStringLiteral("bezz"));
        QVERIFY(loaded.first().capabilities.contains(QStringLiteral("acp.v1")));
        QVERIFY(!loaded.first().capabilities.contains(QStringLiteral("acp.v2")));
        QVERIFY(daemon.healthReport().capabilities.value("acp_v1").toBool());
        QVERIFY(!daemon.healthReport().capabilities.contains("acp_v1_v2"));

        // 2. Verify signed A2A /.well-known/agent-card.json over control.sock (Ed25519 + ML-DSA-65).
        const QJsonObject cardResp = callUnixRpcThreaded(daemon.controlSocketPath(), QStringLiteral("agents.card"));
        const QJsonObject card = cardResp.value("result").toObject();
        QString verifyErr;
        QVERIFY2(verifyAgentCard(card,
                                 daemon.receiptSigner().ed25519PubkeyB64(),
                                 daemon.deviceIdentity().mlDsa65PublicKeyPem(),
                                 &verifyErr),
                 qPrintable(verifyErr));

        // 3. Connect bidirectional NDJSON client on a worker QThread over acp.sock testing
        //    initialize -> session/new -> session/set_mode -> session/set_config_option -> session/prompt + server->client session/request_permission!
        const QString acpSockPath = daemon.acpSocketPath();
        const QString cwdPath = root.path();
        bool acpFlowOk = false;
        QString acpFlowError;
        QEventLoop acpLoop;
        QThread *acpThread = QThread::create([&] {
            QLocalSocket sock;
            sock.connectToServer(acpSockPath);
            if (!sock.waitForConnected(2000)) {
                acpFlowError = QStringLiteral("connect failed: ") + sock.errorString();
                return;
            }
            QByteArray rxBuf;
            QList<QJsonObject> inbound;
            auto sendObj = [&](const QJsonObject &o) {
                sock.write(QJsonDocument(o).toJson(QJsonDocument::Compact) + '\n');
                sock.flush();
                sock.waitForBytesWritten(1000);
            };
            auto readNextLine = [&](int timeoutMs) -> bool {
                const QElapsedTimer t = [] {
                    QElapsedTimer e;
                    e.start();
                    return e;
                }();
                while (!rxBuf.contains('\n')) {
                    const qint64 rem = timeoutMs - t.elapsed();
                    if (rem <= 0)
                        return false;
                    if (sock.bytesAvailable() > 0 || sock.waitForReadyRead(static_cast<int>(rem)))
                        rxBuf.append(sock.readAll());
                }
                while (true) {
                    const qsizetype nl = rxBuf.indexOf('\n');
                    if (nl < 0)
                        break;
                    const QByteArray line = rxBuf.left(nl).trimmed();
                    rxBuf.remove(0, nl + 1);
                    if (!line.isEmpty())
                        inbound.append(QJsonDocument::fromJson(line).object());
                }
                return true;
            };
            auto waitResponseId = [&](int targetId, QJsonObject *out) -> bool {
                QElapsedTimer t;
                t.start();
                while (t.elapsed() < 5000) {
                    for (int i = 0; i < inbound.size(); ++i) {
                        if (inbound[i].contains("id") && inbound[i].value("id").toInt() == targetId && inbound[i].contains("result")) {
                            *out = inbound.takeAt(i);
                            return true;
                        }
                    }
                    if (!readNextLine(1000))
                        continue;
                }
                acpFlowError = QStringLiteral("timeout waiting for id=%1").arg(targetId);
                return false;
            };

            sendObj({{"jsonrpc", "2.0"}, {"id", 1}, {"method", "initialize"},
                     {"params", QJsonObject{{"protocolVersion", 1}, {"clientCapabilities", QJsonObject{}}}}});
            QJsonObject initRes;
            if (!waitResponseId(1, &initRes) || initRes.value("result").toObject().value("protocolVersion").toInt() != 1)
                return;

            sendObj({{"jsonrpc", "2.0"}, {"id", 2}, {"method", "session/new"}, {"params", QJsonObject{{"cwd", cwdPath}}}});
            QJsonObject sessRes;
            if (!waitResponseId(2, &sessRes))
                return;
            const QString sessId = sessRes.value("result").toObject().value("sessionId").toString();
            if (sessId.isEmpty()) {
                acpFlowError = QStringLiteral("empty sessionId");
                return;
            }

            sendObj({{"jsonrpc", "2.0"}, {"id", 3}, {"method", "session/set_mode"}, {"params", QJsonObject{{"sessionId", sessId}, {"modeId", "autopilot"}}}});
            QJsonObject modeRes;
            if (!waitResponseId(3, &modeRes) || !modeRes.contains("result"))
                return;

            sendObj({{"jsonrpc", "2.0"}, {"id", 4}, {"method", "session/set_config_option"}, {"params", QJsonObject{{"sessionId", sessId}, {"configId", "model"}, {"value", "curator-local"}}}});
            QJsonObject cfgRes;
            if (!waitResponseId(4, &cfgRes) || !cfgRes.contains("result"))
                return;

            sendObj({
                {"jsonrpc", "2.0"},
                {"id", 5},
                {"method", "session/prompt"},
                {"params", QJsonObject{
                    {"sessionId", sessId},
                    {"prompt", QJsonArray{QJsonObject{{"type", "text"}, {"text", "[request_permission] curate ambient"}}}},
                }},
            });

            QJsonObject permReq;
            QElapsedTimer pt;
            pt.start();
            while (pt.elapsed() < 5000 && permReq.isEmpty()) {
                for (int i = 0; i < inbound.size(); ++i) {
                    if (inbound[i].value("method").toString() == QLatin1String("session/request_permission")) {
                        permReq = inbound.takeAt(i);
                        break;
                    }
                }
                if (permReq.isEmpty())
                    readNextLine(500);
            }
            if (permReq.isEmpty()) {
                acpFlowError = QStringLiteral("never received session/request_permission");
                return;
            }

            sendObj({
                {"jsonrpc", "2.0"},
                {"id", permReq.value("id")},
                {"result", QJsonObject{{"outcome", QJsonObject{{"outcome", "selected"}, {"optionId", "allow_once"}}}}},
            });

            QJsonObject promptDone;
            if (!waitResponseId(5, &promptDone))
                return;
            if (promptDone.value("result").toObject().value("stopReason").toString() != QLatin1String("end_turn")) {
                acpFlowError = QStringLiteral("unexpected stopReason");
                return;
            }

            bool sawGrantChunk = false;
            for (const QJsonObject &m : inbound) {
                if (m.value("method").toString() == QLatin1String("session/update")) {
                    const QString txt = m.value("params").toObject().value("update").toObject().value("content").toObject().value("text").toString();
                    if (txt.contains(QStringLiteral("granted (allow_once) in mode autopilot")))
                        sawGrantChunk = true;
                }
            }
            if (!sawGrantChunk) {
                acpFlowError = QStringLiteral("missing session/update chunk");
                return;
            }
            acpFlowOk = true;
        });
        QObject::connect(acpThread, &QThread::finished, &acpLoop, &QEventLoop::quit);
        acpThread->start();
        acpLoop.exec();
        acpThread->wait();
        delete acpThread;
        QVERIFY2(acpFlowOk, qPrintable(acpFlowError));
        daemon.stop();
    }

    void meshPrivacyShieldAndMprisRedaction() {
        using namespace OmarchyKit::AgentMesh;
        using namespace OmarchyKit::Core;

        QTemporaryDir root;
        QVERIFY(root.isValid());
        const QString lockDir = root.filePath("privacy-shield.d");
        const QString meshSock = root.filePath("mesh.sock");

        // Mock $OMARCHY_MESH_SOCK UnixJsonRpcServer on its own QThread so synchronous MeshClient AF_UNIX calls succeed cleanly.
        std::atomic<bool> meshShield{false};
        QObject meshWorker;
        QThread meshThread;
        meshWorker.moveToThread(&meshThread);
        meshThread.start();
        UnixJsonRpcServer *meshServer = nullptr;
        QString listenErr;
        bool listenOk = false;
        QMetaObject::invokeMethod(&meshWorker, [&] {
            meshServer = new UnixJsonRpcServer();
            meshServer->setRequestHandler([&](const QString &method, const QJsonValue &params, const QJsonValue &id, const PeerProvenance &) {
                const bool shielded = meshShield.load();
                if (method == QLatin1String("privacy.status")) {
                    return makeJsonRpcResult(id, QJsonObject{
                        {QStringLiteral("shield_active"), shielded},
                        {QStringLiteral("existence_hidden"), shielded},
                        {QStringLiteral("effective_tier"), shielded ? QStringLiteral("local_only") : QStringLiteral("standard")},
                    });
                }
                if (method == QLatin1String("privacy.shield.enable")) {
                    meshShield = true;
                    return makeJsonRpcResult(id, QJsonObject{{QStringLiteral("ok"), true}, {QStringLiteral("params"), params}});
                }
                if (method == QLatin1String("privacy.shield.disable")) {
                    meshShield = false;
                    return makeJsonRpcResult(id, QJsonObject{{QStringLiteral("ok"), true}, {QStringLiteral("params"), params}});
                }
                if (method == QLatin1String("mesh.poll")) {
                    return makeJsonRpcResult(id, QJsonObject{{QStringLiteral("messages"), QJsonArray{QJsonObject{{QStringLiteral("id"), QStringLiteral("msg_1")}}}}});
                }
                if (method == QLatin1String("mesh.send")) {
                    return makeJsonRpcResult(id, QJsonObject{{QStringLiteral("sent"), true}, {QStringLiteral("echo"), params}});
                }
                return makeJsonRpcError(id, kJsonRpcMethodNotFound, method);
            });
            listenOk = meshServer->listen(meshSock, &listenErr);
        }, Qt::BlockingQueuedConnection);
        struct MeshServerCleanup {
            QObject &worker;
            QThread &thread;
            UnixJsonRpcServer *&srv;
            ~MeshServerCleanup() {
                QMetaObject::invokeMethod(&worker, [&] {
                    if (srv) {
                        srv->stop();
                        delete srv;
                        srv = nullptr;
                    }
                }, Qt::BlockingQueuedConnection);
                thread.quit();
                thread.wait();
            }
        } meshCleanup{meshWorker, meshThread, meshServer};
        QVERIFY2(listenOk, qPrintable(listenErr));

        Backend backend(root.filePath("cfg"));
        BezzController bezz(&backend, root.filePath("state"), root.filePath("data"), true, false);
        MprisService mpris;
        connect(&bezz, &BezzController::privacyShieldActiveChanged, &mpris, [&] {
            mpris.setPrivacyRedacted(bezz.privacyShieldActive());
        });

        bezz.setPrivacyLockDir(lockDir);
        bezz.setMeshSocketPath(meshSock);
        QVERIFY(bezz.meshConnected());
        QVERIFY(!bezz.privacyShieldActive());

        // Publish sensitive playback metadata initially.
        mpris.setPlaybackState(
            QStringLiteral("Playing"),
            QStringLiteral("track-99"),
            QStringLiteral("Confidential Unreleased Demo"),
            QStringLiteral("Secret Artist"),
            true,
            QStringLiteral("https://cdn.example/secret-cover.jpg"),
            180000000,
            true);
        QCOMPARE(mpris.metadata().value("xesam:title").toString(), QStringLiteral("Confidential Unreleased Demo"));
        QVERIFY(!mpris.metadata().value("mpris:artUrl").toString().isEmpty());

        // 1. Activate PrivacyShieldLock -> MPRIS2 immediately redacts title & empties artist/artUrl!
        {
            PrivacyShieldLock lock(lockDir);
            QVERIFY(lock.acquire(QStringLiteral("op-shield-1"), QStringLiteral("personal"), PrivacyTier::LocalOnly));
            bezz.refreshTrustState();
            QVERIFY(bezz.privacyShieldActive());
            QCOMPARE(bezz.privacyEffectiveTier(), QStringLiteral("local_only"));
            QVERIFY(mpris.privacyRedacted());
            QCOMPARE(mpris.metadata().value("xesam:title").toString(), QStringLiteral("Omarchy Rocks — Private Session"));
            QVERIFY(!mpris.metadata().contains("xesam:artist"));
            QVERIFY(!mpris.metadata().contains("mpris:artUrl"));
        }

        // Clearing lock restores exact track metadata cleanly!
        bezz.refreshTrustState();
        QVERIFY(!bezz.privacyShieldActive());
        QVERIFY(!mpris.privacyRedacted());
        QCOMPARE(mpris.metadata().value("xesam:title").toString(), QStringLiteral("Confidential Unreleased Demo"));
        QCOMPARE(mpris.metadata().value("mpris:artUrl").toString(), QStringLiteral("https://cdn.example/secret-cover.jpg"));

        // 2. Mesh server shield_active: true ALSO enforces MPRIS2 redaction!
        meshShield = true;
        bezz.refreshTrustState();
        QVERIFY(bezz.privacyShieldActive());
        QCOMPARE(mpris.metadata().value("xesam:title").toString(), QStringLiteral("Omarchy Rocks — Private Session"));
        QVERIFY(!mpris.metadata().contains("mpris:artUrl"));

        meshShield = false;
        bezz.refreshTrustState();
        QVERIFY(!bezz.privacyShieldActive());
        QCOMPARE(mpris.metadata().value("xesam:title").toString(), QStringLiteral("Confidential Unreleased Demo"));

        // 3. MeshClient seam mesh.poll & mesh.send succeed through BezzController.
        const QVariantMap polled = bezz.pollMeshInbox();
        QVERIFY(polled.value("ok").toBool());
        QCOMPARE(polled.value("messages").toList().size(), 1);
        QVERIFY(bezz.sendMeshMessage(QVariantMap{{QStringLiteral("topic"), QStringLiteral("ping")}}));

        // 4. UI-driven enablePrivacyShield / disablePrivacyShield toggles through MeshClient + error feedback when offline.
        QSignalSpy shieldSpy(&bezz, &BezzController::privacyShieldActiveChanged);
        bezz.enablePrivacyShield(QStringLiteral("local_only"), QStringLiteral("operator_toggle"));
        QVERIFY(bezz.privacyShieldActive());
        QVERIFY(bezz.privacyShieldError().isEmpty());
        QVERIFY(mpris.privacyRedacted());
        QVERIFY(shieldSpy.count() >= 1);

        bezz.disablePrivacyShield();
        QVERIFY(!bezz.privacyShieldActive());
        QVERIFY(bezz.privacyShieldError().isEmpty());
        QVERIFY(!mpris.privacyRedacted());

        bezz.setMeshSocketPath(root.filePath("missing-mesh.sock"));
        bezz.enablePrivacyShield();
        QVERIFY(!bezz.privacyShieldActive());
        QVERIFY(!bezz.privacyShieldError().isEmpty());
    }

    void securityAdversarialRegressionsPhase4C() {
        using namespace OmarchyKit::AgentMesh;
        using namespace OmarchyKit::Core;

        QTemporaryDir root;
        QVERIFY(root.isValid());

        // 1. P1 #5: acp.sock rejects sandboxed and browser peers unconditionally,
        //    EVEN when custom bezz.createAcpPromptHandler() is installed!
        {
            Backend backend(root.filePath("acp-cfg"));
            BezzController bezz(&backend, root.filePath("acp-st"), root.filePath("acp-dt"), true, false);
            omarchy::daemon::RocksDaemon daemon;
            omarchy::daemon::RocksDaemonOptions opts;
            opts.runtimeDir = root.filePath("acp-rt");
            opts.stateDir = root.filePath("acp-st");
            opts.dataDir = root.filePath("acp-dt");
            opts.configDir = root.filePath("acp-cfg");
            opts.agentsDir = root.filePath("acp-ag");
            opts.lockDir = root.filePath("acp-lk");
            QVERIFY(daemon.start(opts));
            daemon.setAcpPromptHandler(bezz.createAcpPromptHandler());

            PeerProvenance okPeer = PeerProvenance::inspectPid(::getpid(), ::geteuid(), -1, ::getgid(), true);
            okPeer.verified = true;
            QVERIFY(omarchy::daemon::RocksDaemon::isAllowedAcpPeer(okPeer));

            PeerProvenance sandboxPeer = okPeer;
            sandboxPeer.isSandboxProcess = true;
            QVERIFY(!omarchy::daemon::RocksDaemon::isAllowedAcpPeer(sandboxPeer));

            PeerProvenance browserPeer = okPeer;
            browserPeer.isBrowserOrigin = true;
            QVERIFY(!omarchy::daemon::RocksDaemon::isAllowedAcpPeer(browserPeer));

            for (const PeerProvenance &badPeer : {sandboxPeer, browserPeer}) {
                QList<QJsonObject> outbound;
                AcpServer srv;
                srv.setOutboundSender([&outbound](const QJsonObject &obj) { outbound.append(obj); });
                daemon.attachDefaultAcpHandler(&srv, badPeer);
                srv.feedLine(R"({"jsonrpc":"2.0","id":1,"method":"initialize","params":{"protocolVersion":1,"clientCapabilities":{}}})");
                srv.feedLine(QJsonDocument(QJsonObject{
                    {"jsonrpc", "2.0"},
                    {"id", 2},
                    {"method", "session/new"},
                    {"params", QJsonObject{{"cwd", root.path()}}},
                }).toJson(QJsonDocument::Compact));
                QString sessId;
                for (const QJsonObject &m : outbound) {
                    if (m.value("id").toInt() == 2)
                        sessId = m.value("result").toObject().value("sessionId").toString();
                }
                QVERIFY(!sessId.isEmpty());
                outbound.clear();
                srv.feedLine(QJsonDocument(QJsonObject{
                    {"jsonrpc", "2.0"},
                    {"id", 3},
                    {"method", "session/prompt"},
                    {"params", QJsonObject{
                        {"sessionId", sessId},
                        {"prompt", QJsonArray{QJsonObject{{"type", "text"}, {"text", "hello"}}}},
                    }},
                }).toJson(QJsonDocument::Compact));
                QTRY_VERIFY(!outbound.isEmpty());
                bool sawDenial = false;
                for (const QJsonObject &m : outbound) {
                    if (m.value("id").toInt() == 3 && m.contains("error")
                        && m.value("error").toObject().value("message").toString().contains(QStringLiteral("denied"))) {
                        sawDenial = true;
                    }
                }
                QVERIFY(sawDenial);
            }
            daemon.stop();
        }

        // 2. P1 #6: Embedded-daemon ExceptionGate execution via dispatchControlRpc + elicitation.respond owner lookup & fail-closed redaction!
        {
            Backend backend(root.filePath("emb-cfg"));
            backend.seedDefaultSmartChannelsIfMissing();
            BezzController bezz(&backend, root.filePath("emb-st"), root.filePath("emb-dt"), true, true);
            bezz.setDrivingMode(QStringLiteral("autopilot"));
            QVERIFY(bezz.daemonRunning());
            QVERIFY(bezz.embeddedDaemon() != nullptr);

            SmartChannel targetSc;
            targetSc.title = QStringLiteral("Gate Execute Target");
            targetSc.query = QStringLiteral("ambient");
            MediaItem mi;
            mi.id = QStringLiteral("m1");
            mi.connector = QStringLiteral("archive");
            mi.title = QStringLiteral("Clip");
            mi.durationSec = 30;
            mi.sourceUri = QStringLiteral("https://archive.org/details/t1");
            mi.playableUrl = QStringLiteral("https://archive.org/download/t1/t1.mp4");
            targetSc.items = {mi};
            const QString targetId = backend.saveSmartChannel(targetSc);
            QVERIFY(backend.findSmartChannel(targetId) != nullptr);

            PeerProvenance callerA = PeerProvenance::inspectPid(::getpid(), ::geteuid(), -1, ::getgid(), true);
            callerA.verified = true;
            callerA.isTrustedUiScope = false;

            const QJsonObject rmRpc = bezz.embeddedDaemon()->dispatchMcpRpc(
                QJsonObject{
                    {"jsonrpc", "2.0"},
                    {"id", 1},
                    {"method", "tools/call"},
                    {"params", QJsonObject{
                        {"name", "bezz_remove_channel"},
                        {"arguments", QJsonObject{{"channelId", targetId}, {"confirmed", true}}},
                    }},
                },
                callerA, QStringLiteral("2026-07-28"));
            QVERIFY(rmRpc.value("result").toObject().value("isError").toBool());
            QTRY_VERIFY(bezz.hasPendingExceptionGate());
            const QString cid = bezz.pendingExceptionGate().value("challengeId").toString();
            const QString nonce = bezz.pendingExceptionGate().value("nonce").toString();

            // Without trusted UI window visible, approveExceptionGate MUST fail closed!
            QTest::qWait(430);
            QVERIFY(!bezz.approveExceptionGate(cid, nonce));
            QVERIFY(backend.findSmartChannel(targetId) != nullptr);

            // Once trusted UI is present, approveExceptionGate routes through daemon dispatchControlRpc & EXECUTES deferred deletion!
            bezz.setTrustedUiWindow(nullptr, true);
            QVERIFY(bezz.approveExceptionGate(cid, nonce));
            QTRY_VERIFY(!bezz.hasPendingExceptionGate());
            QVERIFY(backend.findSmartChannel(targetId) == nullptr);

            // Now test elicitation redaction vs trusted UI & owner-matched elicitation.respond!
            bezz.setTrustedUiWindow(nullptr, false);
            const QJsonObject itemObj{
                {"id", "el1"},
                {"title", "Track"},
                {"connector", "archive"},
                {"sourceUri", "https://archive.org/details/el1"},
                {"playableUrl", "https://archive.org/download/el1/el1.mp4"},
            };
            const QJsonObject elCall = bezz.embeddedDaemon()->dispatchMcpRpc(
                QJsonObject{
                    {"jsonrpc", "2.0"},
                    {"id", 2},
                    {"method", "tools/call"},
                    {"params", QJsonObject{
                        {"name", "bezz_create_smart_channel"},
                        {"arguments", QJsonObject{{"items", QJsonArray{itemObj}}}},
                        {"task", QJsonObject{{"ttl", 60000}}},
                    }},
                },
                callerA, QStringLiteral("2026-07-28"));
            QCOMPARE(elCall.value("result").toObject().value("resultType").toString(), QStringLiteral("input_required"));
            // Untrusted UI cannot see elicitationId!
            QVERIFY(bezz.pendingElicitation().value("redacted").toBool());
            QVERIFY(bezz.pendingElicitation().value("elicitationId").toString().isEmpty());
            const QString untrustedEid = elCall.value("result").toObject().value("_meta").toObject()
                                             .value("io.modelcontextprotocol/pending-elicitations").toArray().first().toObject()
                                             .value("elicitationId").toString();
            QVERIFY(!bezz.respondElicitation(untrustedEid, QStringLiteral("accept"), {{"title", "No Scope"}}));

            // Trusted UI unredacts, rejects bogus elicitationId cleanly without wiping state, then resolves callerA's elicitation!
            bezz.setTrustedUiWindow(nullptr, true);
            emit bezz.embeddedDaemon()->pendingElicitationsChanged();
            const QString realEid = bezz.pendingElicitation().value("elicitationId").toString();
            QCOMPARE(realEid, untrustedEid);
            QVERIFY(!bezz.respondElicitation(QStringLiteral("el_nonexistent"), QStringLiteral("accept"), {{"title", "Wrong"}}));
            QVERIFY(bezz.hasPendingElicitation());
            QVERIFY(bezz.respondElicitation(realEid, QStringLiteral("accept"), QVariantMap{{QStringLiteral("title"), QStringLiteral("Owner Fixed")}}));
            QVERIFY(!bezz.hasPendingElicitation());
        }

        // 3. P1 #6 (external daemon polling) & P2 #7 (A2A card signatureVerified ONLY true when cryptographic key matches pinned DeviceIdentity!).
        {
            const QString extRt = root.filePath("ext-rt");
            const QString extSt = root.filePath("ext-st");
            const QString extDt = root.filePath("ext-dt");
            const QString extCfg = root.filePath("ext-cfg");
            const QString extAg = root.filePath("ext-ag");
            const QString otherDt = root.filePath("other-dt");

            QObject daemonWorker;
            QThread daemonThread;
            daemonWorker.moveToThread(&daemonThread);
            daemonThread.start();
            omarchy::daemon::RocksDaemon *extDaemon = nullptr;
            Backend *extBackend = nullptr;
            BezzController *extHostBezz = nullptr;
            bool extOk = false;
            QString extErr;
            QMetaObject::invokeMethod(&daemonWorker, [&] {
                extBackend = new Backend(extCfg);
                extBackend->seedDefaultSmartChannelsIfMissing();
                extHostBezz = new BezzController(extBackend, extSt, extDt, true, false);
                extDaemon = new omarchy::daemon::RocksDaemon();
                omarchy::daemon::RocksDaemonOptions opts;
                opts.runtimeDir = extRt;
                opts.stateDir = extSt;
                opts.dataDir = extDt;
                opts.configDir = extCfg;
                opts.agentsDir = extAg;
                opts.lockDir = root.filePath("ext-lk");
                opts.extraTrustedUiBinaries << QStringLiteral("omarchy_rocks_tests");
                extOk = extDaemon->start(opts, &extErr);
                if (extOk) {
                    extHostBezz->registerToolsInto(extDaemon->mcpServer(), &extDaemon->actionGate());
                    extDaemon->setDeferredToolExecutor([extHostBezz](const QString &t, const QJsonObject &a) {
                        return extHostBezz->executeDeferredGateTool(t, a);
                    });
                }
            }, Qt::BlockingQueuedConnection);
            struct ExtCleanup {
                QObject &worker;
                QThread &thread;
                omarchy::daemon::RocksDaemon *&d;
                BezzController *&b;
                Backend *&bk;
                ~ExtCleanup() {
                    QMetaObject::invokeMethod(&worker, [&] {
                        if (d) { d->stop(); delete d; d = nullptr; }
                        delete b; b = nullptr;
                        delete bk; bk = nullptr;
                    }, Qt::BlockingQueuedConnection);
                    thread.quit();
                    thread.wait();
                }
            } extCleanup{daemonWorker, daemonThread, extDaemon, extHostBezz, extBackend};
            QVERIFY2(extOk, qPrintable(extErr));

            struct EnvRt {
                ~EnvRt() {
                    qunsetenv("OMARCHY_ROCKS_RUNTIME_DIR");
                    qunsetenv("OMARCHY_ROCKS_AGENTS_DIR");
                }
            } envRtGuard;
            qputenv("OMARCHY_ROCKS_RUNTIME_DIR", QFile::encodeName(extRt));
            qputenv("OMARCHY_ROCKS_AGENTS_DIR", QFile::encodeName(extAg));

            // Attaching with a DIFFERENT dataDir/identity MUST fail A2A signatureVerified!
            {
                Backend uiCfg(root.filePath("ui-cfg-bad"));
                BezzController mismatchBezz(&uiCfg, extSt, otherDt, true, true);
                QVERIFY(mismatchBezz.daemonRunning());
                QVERIFY(!mismatchBezz.agentCardSummary().value("signatureVerified").toBool());
            }

            // Attaching with the MATCHING identity directory passes cryptographic verifyAgentCard & polls external gates!
            Backend uiCfg(root.filePath("ui-cfg-ok"));
            BezzController extUiBezz(&uiCfg, extSt, extDt, true, true);
            QVERIFY(extUiBezz.daemonRunning());
            QVERIFY(extUiBezz.agentCardSummary().value("signatureVerified").toBool());

            // Trigger external ExceptionGate via mcp.sock -> refreshTrustState polls gate.list:
            // Build-dir binary cannot forge trusted UI scope, so nonce is redacted & approve fails closed!
            QString extTargetId;
            QMetaObject::invokeMethod(&daemonWorker, [&] {
                SmartChannel sc;
                sc.title = QStringLiteral("Ext Gate Target");
                sc.query = QStringLiteral("chill");
                MediaItem mi;
                mi.id = QStringLiteral("e1");
                mi.connector = QStringLiteral("archive");
                mi.title = QStringLiteral("Clip");
                mi.durationSec = 20;
                mi.sourceUri = QStringLiteral("https://archive.org/details/e1");
                mi.playableUrl = QStringLiteral("https://archive.org/download/e1/e1.mp4");
                sc.items = {mi};
                extTargetId = extBackend->saveSmartChannel(sc);
            }, Qt::BlockingQueuedConnection);
            const QJsonObject extRm = callUnixRpcThreaded(
                extRt + QStringLiteral("/mcp.sock"),
                QStringLiteral("tools/call"),
                QJsonObject{
                    {"name", "bezz_remove_channel"},
                    {"arguments", QJsonObject{{"channelId", extTargetId}, {"confirmed", true}}},
                    {"_meta", QJsonObject{{"io.modelcontextprotocol/protocolVersion", "2026-07-28"}}},
                });
            QVERIFY(extRm.value("result").toObject().value("isError").toBool());
            extUiBezz.refreshTrustState();
            const auto extContent = extRm.value("result").toObject().value("content").toArray();
            QVERIFY(!extContent.isEmpty());
            const auto extCid = QJsonDocument::fromJson(extContent.first().toObject().value("text").toString().toUtf8())
                                    .object().value("challenge_id").toString();
            QVERIFY(!extCid.isEmpty());
            QVERIFY(!extUiBezz.hasPendingExceptionGate());
            QVERIFY(extUiBezz.pendingExceptionGate().value("nonce").toString().isEmpty());
            QVERIFY(!extUiBezz.approveExceptionGate(extCid, QStringLiteral("forged")));

            // Now exercise m_daemonExternal == true full trusted-UI wire roundtrip (gate.list nonce -> gate.resolve -> tool executes + grants)
            // via a proxy control.sock on daemonThread that promotes caller to trusted UI scope for extDaemon.
            const QString trustedRt = root.filePath("trusted-ext-rt");
            QVERIFY(OmarchyKit::Core::FsUtil::ensurePrivateDir0700(trustedRt));
            const QByteArray lockPathBytes = QFile::encodeName(trustedRt + QStringLiteral("/daemon.lock"));
            const int proxyLockFd = ::open(lockPathBytes.constData(), O_CREAT | O_RDWR | O_NOFOLLOW | O_CLOEXEC, 0600);
            QVERIFY(proxyLockFd >= 0);
            QCOMPARE(::flock(proxyLockFd, LOCK_EX | LOCK_NB), 0);
            UnixJsonRpcServer *proxyCtl = nullptr;
            bool proxyListenOk = false;
            QMetaObject::invokeMethod(&daemonWorker, [&] {
                proxyCtl = new UnixJsonRpcServer();
                proxyCtl->setRequestHandler([extDaemon](const QString &method, const QJsonValue &params, const QJsonValue &id, const PeerProvenance &peer) {
                    if (method == QLatin1String("gate.resolve"))
                        QThread::msleep(50);
                    PeerProvenance trusted = peer;
                    trusted.verified = true;
                    trusted.isTrustedUiScope = true;
                    return extDaemon->dispatchControlRpc(method, params, id, trusted);
                });
                proxyListenOk = proxyCtl->listen(trustedRt + QStringLiteral("/control.sock"));
            }, Qt::BlockingQueuedConnection);
            QVERIFY(proxyListenOk);
            qputenv("OMARCHY_ROCKS_RUNTIME_DIR", QFile::encodeName(trustedRt));

            {
                Backend proxyCfg(root.filePath("proxy-cfg"));
                BezzController trustedExtUi(&proxyCfg, extSt, extDt, true, true);
                QVERIFY(trustedExtUi.daemonRunning());
                QVERIFY(trustedExtUi.agentCardSummary().value("signatureVerified").toBool());
                QTRY_VERIFY(trustedExtUi.hasPendingExceptionGate());
                const QString pCid = trustedExtUi.pendingExceptionGate().value("challengeId").toString();
                const QString pNonce = trustedExtUi.pendingExceptionGate().value("nonce").toString();
                QCOMPARE(pCid, extCid);
                QVERIFY(!pNonce.isEmpty());
                QTest::qWait(430);
                QVERIFY(trustedExtUi.approveExceptionGate(pCid, pNonce));
                QVERIFY(trustedExtUi.pendingExceptionGateBusy());
                trustedExtUi.setTrustedUiWindow(nullptr, false);
                trustedExtUi.setMeshSocketPath(root.filePath("absent-mesh.sock"));
                QTRY_VERIFY(!trustedExtUi.pendingExceptionGateBusy());
                QTRY_VERIFY(!trustedExtUi.hasPendingExceptionGate());
            }

            QMetaObject::invokeMethod(&daemonWorker, [&] {
                if (proxyCtl) {
                    proxyCtl->stop();
                    delete proxyCtl;
                    proxyCtl = nullptr;
                }
            }, Qt::BlockingQueuedConnection);
            ::flock(proxyLockFd, LOCK_UN);
            ::close(proxyLockFd);

            bool removedInExt = false;
            QMetaObject::invokeMethod(&daemonWorker, [&] {
                removedInExt = (extBackend->findSmartChannel(extTargetId) == nullptr);
            }, Qt::BlockingQueuedConnection);
            QVERIFY(removedInExt);
        }

        // 4. P2 #7: Dynamic Text elements in BezzConsentSheet.qml Tab 1 & Tab 2 enforce Qt.PlainText.
        {
            Backend backend(root.filePath("qml-cfg"));
            BezzController bezz(&backend, root.filePath("qml-st"), root.filePath("qml-dt"), true, false);
            bezz.grantOsAgent(QStringLiteral("codrive"), true, false, true, true, QStringLiteral("agy"), QStringLiteral("gemini-pro"));
            Theme theme;
            SkinManager skin(root.filePath("qml-skins"));

            QQmlApplicationEngine engine;
            engine.addImportPath(QStringLiteral("qrc:/"));
            engine.addImportPath(QStringLiteral("qrc:/qt/qml"));
            engine.rootContext()->setContextProperty("backend", &backend);
            engine.rootContext()->setContextProperty("bezz", &bezz);
            engine.rootContext()->setContextProperty("theme", &theme);
            engine.rootContext()->setContextProperty("skin", &skin);
            engine.loadData(
                "import QtQuick\n"
                "import QtQuick.Window\n"
                "import 'qrc:/views' as Views\n"
                "Window { visible: true; width: 640; height: 720; Views.BezzConsentSheet { id: sheet; objectName: 'sheet' } }");
            QTRY_VERIFY(!engine.rootObjects().isEmpty());
            auto *win = qobject_cast<QQuickWindow *>(engine.rootObjects().first());
            QVERIFY(win);
            QVERIFY(QTest::qWaitForWindowExposed(win));
            auto *sheet = win->findChild<QObject *>("sheet");
            QVERIFY(sheet);
            QMetaObject::invokeMethod(sheet, "openOnTab", Q_ARG(QVariant, QStringLiteral("permissions")));
            QTRY_VERIFY(sheet->property("opened").toBool());

            int checkedPlain = 0;
            for (const char *tabAndSection : {"harnessRow", "modelRow"}) {
                auto *sec = win->findChild<QQuickItem *>(QLatin1String(tabAndSection));
                QVERIFY2(sec != nullptr, tabAndSection);
                for (QQuickItem *child : sec->findChildren<QQuickItem *>()) {
                    if (child->inherits("QQuickText")) {
                        QCOMPARE(child->property("textFormat").toInt(), static_cast<int>(Qt::PlainText));
                        ++checkedPlain;
                    }
                }
            }

            QMetaObject::invokeMethod(sheet, "openOnTab", Q_ARG(QVariant, QStringLiteral("trust")));
            auto *trustSec = win->findChild<QQuickItem *>("agentsTrustSection");
            QVERIFY(trustSec);
            QTRY_VERIFY(trustSec->isVisible());
            for (QQuickItem *child : trustSec->findChildren<QQuickItem *>()) {
                if (child->inherits("QQuickText")) {
                    QCOMPARE(child->property("textFormat").toInt(), static_cast<int>(Qt::PlainText));
                    ++checkedPlain;
                }
            }
            QVERIFY(checkedPlain >= 10);
        }
    }

    void daemonFirstLaunchLegacyAimvcMigrationAndDesktopCleanup() {
        using namespace OmarchyKit::Core;

        // 1. Direct helper test: migrates config/data/state, removes regular user-owned aimvc.desktop,
        //    refuses to remove symlinked aimvc.desktop, and fails closed on symlinked legacy device.key.
        {
            QTemporaryDir root;
            QVERIFY(root.isValid());
            const QString xdgCfg = root.filePath("xdg-cfg");
            const QString xdgData = root.filePath("xdg-data");
            const QString xdgState = root.filePath("xdg-state");
            QVERIFY(QDir().mkpath(xdgCfg + "/aimvc"));
            QVERIFY(QDir().mkpath(xdgData + "/aimvc"));
            QVERIFY(QDir().mkpath(xdgData + "/applications"));
            QVERIFY(QDir().mkpath(xdgState + "/aimvc"));

            const QByteArray oldCfgEnv = qgetenv("XDG_CONFIG_HOME");
            const QByteArray oldDataEnv = qgetenv("XDG_DATA_HOME");
            const QByteArray oldStateEnv = qgetenv("XDG_STATE_HOME");
            struct XdgGuard {
                QByteArray c, d, s;
                ~XdgGuard() {
                    if (c.isEmpty()) qunsetenv("XDG_CONFIG_HOME"); else qputenv("XDG_CONFIG_HOME", c);
                    if (d.isEmpty()) qunsetenv("XDG_DATA_HOME"); else qputenv("XDG_DATA_HOME", d);
                    if (s.isEmpty()) qunsetenv("XDG_STATE_HOME"); else qputenv("XDG_STATE_HOME", s);
                }
            } guard{oldCfgEnv, oldDataEnv, oldStateEnv};
            qputenv("XDG_CONFIG_HOME", QFile::encodeName(xdgCfg));
            qputenv("XDG_DATA_HOME", QFile::encodeName(xdgData));
            qputenv("XDG_STATE_HOME", QFile::encodeName(xdgState));

            QVERIFY(omarchy::fs::writeAtomicFile(xdgCfg + "/aimvc/config.json", R"({"volume":0.73})", false));
            QVERIFY(omarchy::fs::writeAtomicFile(xdgCfg + "/aimvc/enrollment.json", R"({"deviceId":"dev_legacy"})", true));
            QVERIFY(omarchy::fs::writeAtomicFile(xdgData + "/aimvc/device.key", "LEGACY-PRIVATE-KEY-BYTES", true));
            QVERIFY(omarchy::fs::writeAtomicFile(xdgState + "/aimvc/runtime.json", R"({"pid":123})", true));
            QVERIFY(omarchy::fs::writeAtomicFile(xdgData + "/applications/aimvc.desktop", "[Desktop Entry]\nName=AIMVC\n", false));

            const ::AppIdentity identity;
            QVERIFY(omarchy::fs::migrateLegacyAimvcData(identity));

            QFile migratedCfg(xdgCfg + "/omarchy-rocks/config.json");
            QVERIFY(migratedCfg.open(QIODevice::ReadOnly));
            QCOMPARE(migratedCfg.readAll(), QByteArray(R"({"volume":0.73})"));

            QFile migratedKey(xdgData + "/omarchy-rocks/device.key");
            QVERIFY(migratedKey.open(QIODevice::ReadOnly));
            QCOMPARE(migratedKey.readAll(), QByteArray("LEGACY-PRIVATE-KEY-BYTES"));
            struct stat keySt {};
            QCOMPARE(::lstat(QFile::encodeName(xdgData + "/omarchy-rocks/device.key").constData(), &keySt), 0);
            QCOMPARE(static_cast<int>(keySt.st_mode & 0777), 0600);

            QVERIFY(QFileInfo::exists(xdgState + "/omarchy-rocks/runtime.json"));
            QVERIFY(QFileInfo::exists(xdgCfg + "/omarchy-rocks/.migrated-from-aimvc"));
            // Stale user-owned aimvc.desktop MUST be removed.
            QVERIFY(!QFileInfo::exists(xdgData + "/applications/aimvc.desktop"));

            // Symlinked aimvc.desktop MUST NOT be unlinked!
            const QString targetFile = root.filePath("keep-target.desktop");
            QVERIFY(omarchy::fs::writeAtomicFile(targetFile, "KEEP", false));
            const QString symDesktop = xdgData + "/applications/aimvc.desktop";
            QVERIFY(QFile::link(targetFile, symDesktop));
            QVERIFY(omarchy::fs::migrateLegacyAimvcData(identity));
            struct stat symSt {};
            QCOMPARE(::lstat(QFile::encodeName(symDesktop).constData(), &symSt), 0);
            QVERIFY(S_ISLNK(symSt.st_mode));
            QVERIFY(QFileInfo::exists(targetFile));
        }

        // 2. End-to-end headless `omarchy-rocks --daemon` first launch migrates legacy XDG files & removes aimvc.desktop.
        {
            QTemporaryDir root;
            QVERIFY(root.isValid());
            const QString xdgCfg = root.filePath("xdg-cfg");
            const QString xdgData = root.filePath("xdg-data");
            const QString xdgState = root.filePath("xdg-state");
            const QString xdgRt = root.filePath("xdg-rt");
            const QString agentsDir = root.filePath("agents.d");
            QVERIFY(QDir().mkpath(xdgCfg + "/aimvc"));
            QVERIFY(QDir().mkpath(xdgData + "/aimvc"));
            QVERIFY(QDir().mkpath(xdgData + "/applications"));
            QVERIFY(QDir().mkpath(xdgState + "/aimvc"));
            QVERIFY(QDir().mkpath(xdgRt));

            QVERIFY(omarchy::fs::writeAtomicFile(xdgCfg + "/aimvc/config.json", R"({"volume":0.61})", false));
            QVERIFY(omarchy::fs::writeAtomicFile(xdgData + "/aimvc/device.key", "DAEMON-LEGACY-KEY", true));
            QVERIFY(omarchy::fs::writeAtomicFile(xdgState + "/aimvc/runtime.json", R"({"legacy":true})", true));
            QVERIFY(omarchy::fs::writeAtomicFile(xdgData + "/applications/aimvc.desktop", "[Desktop Entry]\nName=Legacy\n", false));

            const QString binPath = QString::fromUtf8(OMARCHY_ROCKS_TEST_BIN);
            QVERIFY(QFileInfo::exists(binPath));

            auto makeEnv = [&] {
                QProcessEnvironment env = QProcessEnvironment::systemEnvironment();
                env.remove(QStringLiteral("WAYLAND_DISPLAY"));
                env.remove(QStringLiteral("DISPLAY"));
                env.remove(QStringLiteral("QT_QPA_PLATFORM"));
                env.remove(QStringLiteral("LISTEN_PID"));
                env.remove(QStringLiteral("LISTEN_FDS"));
                env.remove(QStringLiteral("LISTEN_FDNAMES"));
                env.insert(QStringLiteral("OMARCHY_ROCKS_MOCK_OMARCHY"), QStringLiteral("1"));
                env.insert(QStringLiteral("XDG_CONFIG_HOME"), xdgCfg);
                env.insert(QStringLiteral("XDG_DATA_HOME"), xdgData);
                env.insert(QStringLiteral("XDG_STATE_HOME"), xdgState);
                env.insert(QStringLiteral("XDG_RUNTIME_DIR"), xdgRt);
                env.insert(QStringLiteral("OMARCHY_ROCKS_AGENTS_DIR"), agentsDir);
                return env;
            };

            QProcess proc;
            proc.setProcessEnvironment(makeEnv());
            proc.start(binPath, {QStringLiteral("--daemon")});
            QVERIFY2(proc.waitForStarted(5000), qPrintable(proc.errorString()));

            const QString ctlSock = xdgRt + QStringLiteral("/omarchy-rocks/control.sock");
            QJsonObject health;
            QTRY_VERIFY_WITH_TIMEOUT(([&]() {
                if (proc.state() != QProcess::Running)
                    return false;
                if (!QFileInfo::exists(ctlSock))
                    return false;
                const QJsonObject resp = UnixJsonRpcClient::call(ctlSock, QStringLiteral("health.v2"), QJsonObject{}, 300);
                health = resp.value(QStringLiteral("result")).toObject();
                return !health.isEmpty();
            }()), 10000);

            // Verify legacy data migrated BEFORE daemon served health.v2.
            QVERIFY(QFileInfo::exists(xdgCfg + "/omarchy-rocks/.migrated-from-aimvc"));
            QFile cfgFile(xdgCfg + "/omarchy-rocks/config.json");
            QVERIFY(cfgFile.open(QIODevice::ReadOnly));
            QVERIFY(cfgFile.readAll().contains("0.61"));
            QFile keyFile(xdgData + "/omarchy-rocks/device.key");
            QVERIFY(keyFile.open(QIODevice::ReadOnly));
            QCOMPARE(keyFile.readAll(), QByteArray("DAEMON-LEGACY-KEY"));
            QVERIFY(QFileInfo::exists(xdgState + "/omarchy-rocks/runtime.json"));
            QVERIFY(!QFileInfo::exists(xdgData + "/applications/aimvc.desktop"));

            proc.terminate();
            if (!proc.waitForFinished(5000)) {
                proc.kill();
                proc.waitForFinished(2000);
            }
        }

        // 3. Headless `omarchy-rocks --daemon` MUST fail closed (non-zero exit) when legacy device.key is a symlink!
        {
            QTemporaryDir root;
            QVERIFY(root.isValid());
            const QString xdgCfg = root.filePath("xdg-cfg");
            const QString xdgData = root.filePath("xdg-data");
            const QString xdgState = root.filePath("xdg-state");
            const QString xdgRt = root.filePath("xdg-rt");
            QVERIFY(QDir().mkpath(xdgCfg + "/aimvc"));
            QVERIFY(QDir().mkpath(xdgData + "/aimvc"));
            QVERIFY(QDir().mkpath(xdgState + "/aimvc"));
            QVERIFY(QDir().mkpath(xdgRt));
            const QString secretTarget = root.filePath("outside-secret");
            QVERIFY(omarchy::fs::writeAtomicFile(secretTarget, "DO-NOT-FOLLOW", true));
            QVERIFY(QFile::link(secretTarget, xdgData + "/aimvc/device.key"));

            QProcessEnvironment env = QProcessEnvironment::systemEnvironment();
            env.remove(QStringLiteral("WAYLAND_DISPLAY"));
            env.remove(QStringLiteral("DISPLAY"));
            env.remove(QStringLiteral("QT_QPA_PLATFORM"));
            env.insert(QStringLiteral("OMARCHY_ROCKS_MOCK_OMARCHY"), QStringLiteral("1"));
            env.insert(QStringLiteral("XDG_CONFIG_HOME"), xdgCfg);
            env.insert(QStringLiteral("XDG_DATA_HOME"), xdgData);
            env.insert(QStringLiteral("XDG_STATE_HOME"), xdgState);
            env.insert(QStringLiteral("XDG_RUNTIME_DIR"), xdgRt);

            QProcess badProc;
            badProc.setProcessEnvironment(env);
            badProc.start(QString::fromUtf8(OMARCHY_ROCKS_TEST_BIN), {QStringLiteral("--daemon")});
            QVERIFY(badProc.waitForFinished(5000));
            QVERIFY(badProc.exitCode() != 0);
            QVERIFY(!QFileInfo::exists(xdgData + "/omarchy-rocks/device.key"));
            QVERIFY(!QFileInfo::exists(xdgCfg + "/omarchy-rocks/.migrated-from-aimvc"));
        }
    }

    void asyncMcpToolNonBlockingAndClientDisconnectSafety() {
        using namespace OmarchyKit::AgentMesh;
        using namespace OmarchyKit::Core;

        QTemporaryDir root;
        QVERIFY(root.isValid());
        Backend backend(root.filePath("cfg"));
        BezzController bezz(&backend, root.filePath("state"), root.filePath("data"), true, false);

        omarchy::daemon::RocksDaemon daemon;
        omarchy::daemon::RocksDaemonOptions opts;
        opts.runtimeDir = root.filePath("rt");
        opts.stateDir = root.filePath("state");
        opts.dataDir = root.filePath("data");
        opts.configDir = root.filePath("cfg");
        opts.agentsDir = root.filePath("agents.d");
        opts.lockDir = root.filePath("lock.d");
        opts.startLoopbackHttp = false;
        QString startErr;
        QVERIFY2(daemon.start(opts, &startErr), qPrintable(startErr));
        bezz.registerToolsInto(daemon.mcpServer(), &daemon.actionGate());

        // Register a slow async tool directly on McpServer to verify non-blocking continuation dispatch
        // and safe cancellation/survival on client disconnect and daemon shutdown.
        std::atomic<int> stopObservedCount{0};
        std::atomic<int> timerFiredCount{0};
        McpToolSpec slowSpec;
        slowSpec.name = QStringLiteral("bezz_test_slow_async");
        slowSpec.description = QStringLiteral("Delayed async test tool");
        slowSpec.readOnlyHint = true;
        QPointer<McpServer> mcpGuard(&daemon.mcpServer());
        daemon.mcpServer().registerAsyncTool(
            slowSpec,
            [mcpGuard, &stopObservedCount, &timerFiredCount](
                const QJsonObject &args,
                const McpRequestContext &,
                std::stop_token stopToken,
                std::function<void(const QJsonObject &result)> complete
            ) {
                const int delayMs = args.value(QStringLiteral("delayMs")).toInt(160);
                const QString tag = args.value(QStringLiteral("tag")).toString(QStringLiteral("ok"));
                QTimer::singleShot(delayMs, [mcpGuard, &stopObservedCount, &timerFiredCount, stopToken, complete = std::move(complete), tag]() {
                    timerFiredCount.fetch_add(1, std::memory_order_acq_rel);
                    if (stopToken.stop_requested())
                        stopObservedCount.fetch_add(1, std::memory_order_acq_rel);
                    if (!mcpGuard)
                        return;
                    complete(QJsonObject{
                        {QStringLiteral("ok"), true},
                        {QStringLiteral("tag"), tag},
                    });
                });
            });

        // 1. Concurrent RPCs on mcp.sock: fast RPC completes BEFORE slow async tool finishes (zero nested QEventLoop!).
        QLocalSocket slowSock;
        slowSock.connectToServer(daemon.mcpSocketPath());
        QVERIFY(slowSock.waitForConnected(2000));

        QLocalSocket fastSock;
        fastSock.connectToServer(daemon.mcpSocketPath());
        QVERIFY(fastSock.waitForConnected(2000));

        QStringList completionOrder;
        QJsonObject slowReply;
        QJsonObject fastReply;
        QByteArray slowBuf;
        QByteArray fastBuf;

        QObject::connect(&slowSock, &QLocalSocket::readyRead, &slowSock, [&] {
            slowBuf.append(slowSock.readAll());
            const qsizetype nl = slowBuf.indexOf('\n');
            if (nl >= 0) {
                slowReply = QJsonDocument::fromJson(slowBuf.left(nl)).object();
                slowBuf.remove(0, nl + 1);
                completionOrder.append(QStringLiteral("slow"));
            }
        });
        QObject::connect(&fastSock, &QLocalSocket::readyRead, &fastSock, [&] {
            fastBuf.append(fastSock.readAll());
            const qsizetype nl = fastBuf.indexOf('\n');
            if (nl >= 0) {
                fastReply = QJsonDocument::fromJson(fastBuf.left(nl)).object();
                fastBuf.remove(0, nl + 1);
                completionOrder.append(QStringLiteral("fast"));
            }
        });

        const QJsonObject slowReq{
            {QStringLiteral("jsonrpc"), QStringLiteral("2.0")},
            {QStringLiteral("id"), QStringLiteral("slow-1")},
            {QStringLiteral("method"), QStringLiteral("tools/call")},
            {QStringLiteral("params"), QJsonObject{
                {QStringLiteral("name"), QStringLiteral("bezz_test_slow_async")},
                {QStringLiteral("arguments"), QJsonObject{{QStringLiteral("delayMs"), 180}, {QStringLiteral("tag"), QStringLiteral("alpha")}}},
                {QStringLiteral("_meta"), QJsonObject{{QString::fromLatin1(kMcpMetaProtocolVersion), QString::fromLatin1(kMcpVersion2026)}}},
            }},
        };
        const QJsonObject fastReq{
            {QStringLiteral("jsonrpc"), QStringLiteral("2.0")},
            {QStringLiteral("id"), QStringLiteral("fast-1")},
            {QStringLiteral("method"), QStringLiteral("tools/list")},
            {QStringLiteral("params"), QJsonObject{
                {QStringLiteral("_meta"), QJsonObject{{QString::fromLatin1(kMcpMetaProtocolVersion), QString::fromLatin1(kMcpVersion2026)}}},
            }},
        };

        slowSock.write(QJsonDocument(slowReq).toJson(QJsonDocument::Compact) + '\n');
        slowSock.flush();
        QTest::qWait(15);
        fastSock.write(QJsonDocument(fastReq).toJson(QJsonDocument::Compact) + '\n');
        fastSock.flush();

        QTRY_COMPARE_WITH_TIMEOUT(completionOrder.size(), 2, 3000);
        QCOMPARE(completionOrder.at(0), QStringLiteral("fast"));
        QCOMPARE(completionOrder.at(1), QStringLiteral("slow"));
        QCOMPARE(fastReply.value("id").toString(), QStringLiteral("fast-1"));
        QVERIFY(fastReply.value("result").toObject().value("tools").toArray().size() >= 28);
        QCOMPARE(slowReply.value("id").toString(), QStringLiteral("slow-1"));
        const QJsonObject slowPayload = QJsonDocument::fromJson(
            slowReply.value("result").toObject().value("content").toArray().first().toObject().value("text").toString().toUtf8()).object();
        QVERIFY(slowPayload.value("ok").toBool());
        QCOMPARE(slowPayload.value("tag").toString(), QStringLiteral("alpha"));

        slowSock.disconnectFromServer();
        fastSock.disconnectFromServer();

        // 2. Client disconnects mid-flight BEFORE async tool completes -> stopToken signalled & zero UAF/crash.
        {
            QLocalSocket discSock;
            discSock.connectToServer(daemon.mcpSocketPath());
            QVERIFY(discSock.waitForConnected(2000));
            const QJsonObject discReq{
                {QStringLiteral("jsonrpc"), QStringLiteral("2.0")},
                {QStringLiteral("id"), QStringLiteral("disc-1")},
                {QStringLiteral("method"), QStringLiteral("tools/call")},
                {QStringLiteral("params"), QJsonObject{
                    {QStringLiteral("name"), QStringLiteral("bezz_test_slow_async")},
                    {QStringLiteral("arguments"), QJsonObject{{QStringLiteral("delayMs"), 120}, {QStringLiteral("tag"), QStringLiteral("gone")}}},
                    {QStringLiteral("_meta"), QJsonObject{{QString::fromLatin1(kMcpMetaProtocolVersion), QString::fromLatin1(kMcpVersion2026)}}},
                }},
            };
            discSock.write(QJsonDocument(discReq).toJson(QJsonDocument::Compact) + '\n');
            discSock.flush();
            QTest::qWait(20);
            discSock.abort();
        }
        QTRY_VERIFY_WITH_TIMEOUT(timerFiredCount.load(std::memory_order_acquire) >= 2, 2000);
        QVERIFY(stopObservedCount.load(std::memory_order_acquire) >= 1);

        // Server remains healthy after mid-flight disconnect.
        const QJsonObject afterDisc = callUnixRpcThreaded(
            daemon.mcpSocketPath(),
            QStringLiteral("tools/list"),
            QJsonObject{{QStringLiteral("_meta"), QJsonObject{{QString::fromLatin1(kMcpMetaProtocolVersion), QString::fromLatin1(kMcpVersion2026)}}}});
        QVERIFY(afterDisc.value("result").toObject().value("tools").toArray().size() >= 28);

        // 3. Daemon stops cleanly while an async tool timer is still pending -> zero UAF under ASan.
        {
            QLocalSocket stopSock;
            stopSock.connectToServer(daemon.mcpSocketPath());
            QVERIFY(stopSock.waitForConnected(2000));
            const QJsonObject stopReq{
                {QStringLiteral("jsonrpc"), QStringLiteral("2.0")},
                {QStringLiteral("id"), QStringLiteral("stop-1")},
                {QStringLiteral("method"), QStringLiteral("tools/call")},
                {QStringLiteral("params"), QJsonObject{
                    {QStringLiteral("name"), QStringLiteral("bezz_test_slow_async")},
                    {QStringLiteral("arguments"), QJsonObject{{QStringLiteral("delayMs"), 100}, {QStringLiteral("tag"), QStringLiteral("shutdown")}}},
                    {QStringLiteral("_meta"), QJsonObject{{QString::fromLatin1(kMcpMetaProtocolVersion), QString::fromLatin1(kMcpVersion2026)}}},
                }},
            };
            stopSock.write(QJsonDocument(stopReq).toJson(QJsonDocument::Compact) + '\n');
            stopSock.flush();
            QTest::qWait(20);
            daemon.stop();
        }
        QTRY_VERIFY_WITH_TIMEOUT(timerFiredCount.load(std::memory_order_acquire) >= 3, 2000);
    }

    void loopbackHttpProvenanceRequireGrantAndBridgeProtocolForwarding() {
        using namespace OmarchyKit::AgentMesh;
        using namespace OmarchyKit::Core;

        // 1. Static loopback HTTP peer provenance contract.
        const PeerProvenance staticHttpPeer = omarchy::daemon::RocksDaemon::makeLoopbackHttpPeer();
        QCOMPARE(staticHttpPeer.authChannel, PeerAuthChannel::LoopbackBearerToken);
        QCOMPARE(staticHttpPeer.pid, static_cast<int64_t>(-1));
        QCOMPARE(staticHttpPeer.startTimeTicks, static_cast<uint64_t>(0));
        QVERIFY(!staticHttpPeer.verified);
        QVERIFY(!staticHttpPeer.isTrustedUiScope);
        QCOMPARE(staticHttpPeer.uid, static_cast<uint32_t>(::geteuid()));

        // 2. End-to-end loopback HTTP peer provenance + spoof-tamper sanitization.
        struct ScopedLoopbackEnv {
            ~ScopedLoopbackEnv() { qunsetenv("OMARCHY_ROCKS_ENABLE_LOOPBACK_TCP"); }
        } envGuard;
        qputenv("OMARCHY_ROCKS_ENABLE_LOOPBACK_TCP", "1");

        QTemporaryDir root;
        QVERIFY(root.isValid());
        Backend backend(root.filePath("cfg"));
        BezzController bezz(&backend, root.filePath("state"), root.filePath("data"), true, false);

        omarchy::daemon::RocksDaemon daemon;
        omarchy::daemon::RocksDaemonOptions opts;
        opts.runtimeDir = root.filePath("rt");
        opts.stateDir = root.filePath("state");
        opts.dataDir = root.filePath("data");
        opts.configDir = root.filePath("cfg");
        opts.agentsDir = root.filePath("agents.d");
        opts.lockDir = root.filePath("lock.d");
        opts.startLoopbackHttp = true;
        opts.requireRuntimeGrant = false;
        QString startErr;
        QVERIFY2(daemon.start(opts, &startErr), qPrintable(startErr));
        QVERIFY(daemon.isLoopbackHttpListening());
        bezz.registerToolsInto(daemon.mcpServer(), &daemon.actionGate());

        McpToolSpec inspectSpec;
        inspectSpec.name = QStringLiteral("bezz_test_inspect_peer");
        inspectSpec.description = QStringLiteral("Returns caller provenance fields");
        inspectSpec.readOnlyHint = true;
        daemon.mcpServer().registerAsyncTool(
            inspectSpec,
            [](const QJsonObject &, const McpRequestContext &ctx, std::stop_token, std::function<void(const QJsonObject &)> complete) {
                complete(QJsonObject{
                    {QStringLiteral("ok"), true},
                    {QStringLiteral("pid"), static_cast<qint64>(ctx.provenance.pid)},
                    {QStringLiteral("startTimeTicks"), static_cast<qint64>(ctx.provenance.startTimeTicks)},
                    {QStringLiteral("verified"), ctx.provenance.verified},
                    {QStringLiteral("isTrustedUiScope"), ctx.provenance.isTrustedUiScope},
                    {QStringLiteral("authChannel"), peerAuthChannelToString(ctx.provenance.authChannel)},
                    {QStringLiteral("uid"), static_cast<qint64>(ctx.provenance.uid)},
                    {QStringLiteral("callerId"), ctx.callerId},
                });
            });

        QNetworkAccessManager nam;
        const QString mcpUrl = daemon.loopbackHttpOrigin() + QStringLiteral("/mcp");
        const auto httpResp = postJsonSync(
            nam,
            mcpUrl,
            QJsonDocument(QJsonObject{
                {QStringLiteral("jsonrpc"), QStringLiteral("2.0")},
                {QStringLiteral("id"), 1},
                {QStringLiteral("method"), QStringLiteral("tools/call")},
                {QStringLiteral("params"), QJsonObject{
                    {QStringLiteral("name"), QStringLiteral("bezz_test_inspect_peer")},
                    {QStringLiteral("arguments"), QJsonObject{}},
                }},
            }).toJson(QJsonDocument::Compact),
            daemon.loopbackBearerToken(),
            {},
            QString::fromLatin1(kMcpVersion2026));
        QCOMPARE(httpResp.first, 200);
        const QJsonObject httpRpc = QJsonDocument::fromJson(httpResp.second).object();
        const QJsonObject peerPayload = QJsonDocument::fromJson(
            httpRpc.value("result").toObject().value("content").toArray().first().toObject().value("text").toString().toUtf8()).object();
        QVERIFY(peerPayload.value("ok").toBool());
        QCOMPARE(peerPayload.value("pid").toInteger(), static_cast<qint64>(-1));
        QCOMPARE(peerPayload.value("startTimeTicks").toInteger(), static_cast<qint64>(0));
        QCOMPARE(peerPayload.value("verified").toBool(), false);
        QCOMPARE(peerPayload.value("isTrustedUiScope").toBool(), false);
        QCOMPARE(peerPayload.value("authChannel").toString(), QStringLiteral("loopback_bearer_token"));
        QCOMPARE(peerPayload.value("uid").toInteger(), static_cast<qint64>(::geteuid()));

        // Tampered LoopbackBearerToken peer claiming isTrustedUiScope=true & fake pid MUST still be sanitized!
        PeerProvenance tamperedHttpPeer = staticHttpPeer;
        tamperedHttpPeer.verified = true;
        tamperedHttpPeer.pid = ::getpid();
        tamperedHttpPeer.startTimeTicks = 99999;
        tamperedHttpPeer.isTrustedUiScope = true;
        const QJsonObject sanitizedRpc = daemon.dispatchMcpRpc(
            QJsonObject{
                {QStringLiteral("jsonrpc"), QStringLiteral("2.0")},
                {QStringLiteral("id"), 2},
                {QStringLiteral("method"), QStringLiteral("tools/call")},
                {QStringLiteral("params"), QJsonObject{
                    {QStringLiteral("name"), QStringLiteral("bezz_test_inspect_peer")},
                    {QStringLiteral("arguments"), QJsonObject{}},
                }},
            },
            tamperedHttpPeer,
            QString::fromLatin1(kMcpVersion2026));
        const QJsonObject sanitizedPayload = QJsonDocument::fromJson(
            sanitizedRpc.value("result").toObject().value("content").toArray().first().toObject().value("text").toString().toUtf8()).object();
        QCOMPARE(sanitizedPayload.value("pid").toInteger(), static_cast<qint64>(-1));
        QCOMPARE(sanitizedPayload.value("verified").toBool(), false);
        QCOMPARE(sanitizedPayload.value("isTrustedUiScope").toBool(), false);

        // Unverified Unknown-channel peer MUST be denied.
        PeerProvenance badPeer;
        badPeer.uid = ::geteuid();
        const QJsonObject badResp = daemon.dispatchMcpRpc(
            QJsonObject{{QStringLiteral("jsonrpc"), QStringLiteral("2.0")}, {QStringLiteral("id"), 3}, {QStringLiteral("method"), QStringLiteral("tools/list")}},
            badPeer,
            QString::fromLatin1(kMcpVersion2026));
        QVERIFY(badResp.contains("error"));
        QCOMPARE(badResp.value("error").toObject().value("code").toInt(), kJsonRpcAccessDenied);

        // 3. Stdio `--mcp-bridge` forwards Mcp-Protocol-Version across mcp.sock after initialize!
        {
            QProcess bridge;
            QProcessEnvironment env = QProcessEnvironment::systemEnvironment();
            env.insert(QStringLiteral("OMARCHY_ROCKS_MCP_SOCK"), daemon.mcpSocketPath());
            env.remove(QStringLiteral("OMARCHY_RUNTIME_GRANT"));
            env.remove(QStringLiteral("MCP_PROTOCOL_VERSION"));
            bridge.setProcessEnvironment(env);
            bridge.start(QString::fromUtf8(OMARCHY_ROCKS_TEST_BIN), {QStringLiteral("--mcp-bridge")});
            QVERIFY(bridge.waitForStarted(3000));
            const QByteArray input =
                R"({"jsonrpc":"2.0","id":1,"method":"initialize","params":{"protocolVersion":"2026-07-28"}})" "\n"
                R"({"jsonrpc":"2.0","id":2,"method":"tools/list","params":{}})" "\n";
            bridge.write(input);
            bridge.closeWriteChannel();
            QTRY_COMPARE_WITH_TIMEOUT(bridge.state(), QProcess::NotRunning, 5000);
            QCOMPARE(bridge.exitCode(), 0);
            const QList<QByteArray> outLines = bridge.readAllStandardOutput().trimmed().split('\n');
            QCOMPARE(outLines.size(), 2);
            const QJsonObject initOut = QJsonDocument::fromJson(outLines.at(0)).object();
            QCOMPARE(initOut.value("result").toObject().value("protocolVersion").toString(), QString::fromLatin1(kMcpVersion2026));
            const QJsonObject listOut = QJsonDocument::fromJson(outLines.at(1)).object();
            QVERIFY(!listOut.contains("error"));
            QCOMPARE(listOut.value("result").toObject().value("resultType").toString(), QStringLiteral("complete"));
            QVERIFY(listOut.value("result").toObject().value("tools").toArray().size() >= 27);
        }

        daemon.stop();

        // 4. RocksDaemonOptions::requireRuntimeGrant = true fails closed when grant is omitted on mcp.sock.
        QTemporaryDir grantRoot;
        QVERIFY(grantRoot.isValid());
        Backend grantBackend(grantRoot.filePath("cfg"));
        BezzController grantBezz(&grantBackend, grantRoot.filePath("state"), grantRoot.filePath("data"), true, false);
        omarchy::daemon::RocksDaemon grantDaemon;
        omarchy::daemon::RocksDaemonOptions grantOpts;
        grantOpts.runtimeDir = grantRoot.filePath("rt");
        grantOpts.stateDir = grantRoot.filePath("state");
        grantOpts.dataDir = grantRoot.filePath("data");
        grantOpts.configDir = grantRoot.filePath("cfg");
        grantOpts.agentsDir = grantRoot.filePath("agents.d");
        grantOpts.lockDir = grantRoot.filePath("lock.d");
        grantOpts.startLoopbackHttp = false;
        grantOpts.requireRuntimeGrant = true;
        QVERIFY2(grantDaemon.start(grantOpts, &startErr), qPrintable(startErr));
        grantBezz.registerToolsInto(grantDaemon.mcpServer(), &grantDaemon.actionGate());

        // tools/list without grant is still allowed for discovery.
        const QJsonObject listNoGrant = callUnixRpcThreaded(
            grantDaemon.mcpSocketPath(),
            QStringLiteral("tools/list"),
            QJsonObject{{QStringLiteral("_meta"), QJsonObject{{QString::fromLatin1(kMcpMetaProtocolVersion), QString::fromLatin1(kMcpVersion2026)}}}});
        QVERIFY(!listNoGrant.contains("error"));
        QVERIFY(listNoGrant.value("result").toObject().value("tools").toArray().size() >= 27);

        // tools/call without grant MUST fail closed with "runtime_grant_required"!
        const QJsonObject callNoGrant = callUnixRpcThreaded(
            grantDaemon.mcpSocketPath(),
            QStringLiteral("tools/call"),
            QJsonObject{
                {QStringLiteral("name"), QStringLiteral("bezz_get_state")},
                {QStringLiteral("arguments"), QJsonObject{}},
                {QStringLiteral("_meta"), QJsonObject{{QString::fromLatin1(kMcpMetaProtocolVersion), QString::fromLatin1(kMcpVersion2026)}}},
            });
        QVERIFY(callNoGrant.contains("error"));
        QCOMPARE(callNoGrant.value("error").toObject().value("code").toInt(), kJsonRpcAccessDenied);
        QCOMPARE(callNoGrant.value("error").toObject().value("message").toString(), QStringLiteral("runtime_grant_required"));

        // tools/call WITH a valid signed read-only mcp.sock RuntimeGrant succeeds for read tools, denies write tools!
        MintRuntimeGrantRequest readReq;
        readReq.issuerKind = QStringLiteral("omarchy-rocks");
        readReq.subjectId = QStringLiteral("mcp.sock");
        readReq.missionId = QStringLiteral("require-grant-test");
        readReq.capabilities = {QStringLiteral("mcp:read")};
        const auto readGrant = grantDaemon.grantStore().mintLocalGrant(readReq, grantDaemon.receiptSigner());
        QVERIFY(readGrant.has_value());

        const QJsonObject callWithGrant = callUnixRpcThreaded(
            grantDaemon.mcpSocketPath(),
            QStringLiteral("tools/call"),
            QJsonObject{
                {QStringLiteral("name"), QStringLiteral("bezz_get_state")},
                {QStringLiteral("arguments"), QJsonObject{}},
                {QStringLiteral("_meta"), QJsonObject{
                    {QString::fromLatin1(kMcpMetaProtocolVersion), QString::fromLatin1(kMcpVersion2026)},
                    {QStringLiteral("omarchy.dev/runtimeGrant"), readGrant->toJson()},
                }},
            });
        QVERIFY(!callWithGrant.contains("error"));
        const QJsonObject statePayload = QJsonDocument::fromJson(
            callWithGrant.value("result").toObject().value("content").toArray().first().toObject().value("text").toString().toUtf8()).object();
        QVERIFY(statePayload.value("ok").toBool());

        const QJsonObject writeWithReadGrant = callUnixRpcThreaded(
            grantDaemon.mcpSocketPath(),
            QStringLiteral("tools/call"),
            QJsonObject{
                {QStringLiteral("name"), QStringLiteral("bezz_set_volume")},
                {QStringLiteral("arguments"), QJsonObject{{QStringLiteral("volume"), 0.5}}},
                {QStringLiteral("_meta"), QJsonObject{
                    {QString::fromLatin1(kMcpMetaProtocolVersion), QString::fromLatin1(kMcpVersion2026)},
                    {QStringLiteral("omarchy.dev/runtimeGrant"), readGrant->toJson()},
                }},
            });
        QVERIFY(writeWithReadGrant.contains("error"));
        QCOMPARE(writeWithReadGrant.value("error").toObject().value("message").toString(), QStringLiteral("runtime_grant_capability_denied"));

        grantDaemon.stop();
    }

    void loopbackHttpSessionIsolationTasksListAndGrantToolCall() {
        using namespace OmarchyKit::AgentMesh;
        using namespace OmarchyKit::Core;

        // 1. Un-granted loopback HTTP bearer peer derives "http-bearer" (NOT "http-bearer:<uid>").
        const PeerProvenance staticHttpPeer = omarchy::daemon::RocksDaemon::makeLoopbackHttpPeer();
        QCOMPARE(omarchy::daemon::RocksDaemon::deriveCallerId(staticHttpPeer), QStringLiteral("http-bearer"));
        QCOMPARE(omarchy::daemon::RocksDaemon::deriveCallerId(staticHttpPeer, QStringLiteral("mcp25_abc")),
                 QStringLiteral("session:mcp25_abc"));

        struct ScopedLoopbackEnv {
            ~ScopedLoopbackEnv() { qunsetenv("OMARCHY_ROCKS_ENABLE_LOOPBACK_TCP"); }
        } envGuard;
        qputenv("OMARCHY_ROCKS_ENABLE_LOOPBACK_TCP", "1");

        QTemporaryDir root;
        QVERIFY(root.isValid());
        Backend backend(root.filePath("cfg"));
        backend.seedDefaultSmartChannelsIfMissing();
        BezzController bezz(&backend, root.filePath("state"), root.filePath("data"), true, false);

        omarchy::daemon::RocksDaemon daemon;
        omarchy::daemon::RocksDaemonOptions opts;
        opts.runtimeDir = root.filePath("rt");
        opts.stateDir = root.filePath("state");
        opts.dataDir = root.filePath("data");
        opts.configDir = root.filePath("cfg");
        opts.agentsDir = root.filePath("agents.d");
        opts.lockDir = root.filePath("lock.d");
        opts.startLoopbackHttp = true;
        QString startErr;
        QVERIFY2(daemon.start(opts, &startErr), qPrintable(startErr));
        bezz.registerToolsInto(daemon.mcpServer(), &daemon.actionGate());

        QNetworkAccessManager nam;
        const QString mcpUrl = daemon.loopbackHttpOrigin() + QStringLiteral("/mcp");
        const QString tok = daemon.loopbackBearerToken();

        // 2. Stateless 2026-07-28 HTTP tasks/list WITHOUT a stateful session MUST be blocked!
        const auto statelessList = postJsonSync(
            nam,
            mcpUrl,
            QJsonDocument(QJsonObject{
                {QStringLiteral("jsonrpc"), QStringLiteral("2.0")},
                {QStringLiteral("id"), 1},
                {QStringLiteral("method"), QStringLiteral("tasks/list")},
                {QStringLiteral("params"), QJsonObject{}},
            }).toJson(QJsonDocument::Compact),
            tok,
            {},
            QString::fromLatin1(kMcpVersion2026));
        QCOMPARE(statelessList.first, 200);
        const QJsonObject statelessErr = QJsonDocument::fromJson(statelessList.second).object().value("error").toObject();
        QCOMPARE(statelessErr.value("code").toInt(), -32001);
        QCOMPARE(statelessErr.value("message").toString(), QStringLiteral("tasks_list_requires_scoped_caller"));

        // 3. Two independent 2025-11-25 HTTP sessions bind to "session:<sid1>" vs "session:<sid2>" cleanly.
        const auto init1 = postJsonSync(
            nam, mcpUrl, R"({"jsonrpc":"2.0","id":2,"method":"initialize","params":{"protocolVersion":"2025-11-25"}})", tok);
        const auto init2 = postJsonSync(
            nam, mcpUrl, R"({"jsonrpc":"2.0","id":3,"method":"initialize","params":{"protocolVersion":"2025-11-25"}})", tok);
        QCOMPARE(init1.first, 200);
        QCOMPARE(init2.first, 200);
        const QString sid1 = QJsonDocument::fromJson(init1.second).object().value("result").toObject().value("sessionId").toString();
        const QString sid2 = QJsonDocument::fromJson(init2.second).object().value("result").toObject().value("sessionId").toString();
        QVERIFY(sid1.startsWith(QStringLiteral("mcp25_")));
        QVERIFY(sid2.startsWith(QStringLiteral("mcp25_")));
        QVERIFY(sid1 != sid2);

        // HTTP loopback ignores _meta.sessionId / params.sessionId when Mcp-Session-Id header is omitted.
        const auto bodyFallbackAttempt = postJsonSync(
            nam,
            mcpUrl,
            QJsonDocument(QJsonObject{
                {QStringLiteral("jsonrpc"), QStringLiteral("2.0")},
                {QStringLiteral("id"), 4},
                {QStringLiteral("method"), QStringLiteral("tools/list")},
                {QStringLiteral("params"), QJsonObject{
                    {QStringLiteral("sessionId"), sid1},
                    {QStringLiteral("_meta"), QJsonObject{{QStringLiteral("sessionId"), sid1}}},
                }},
            }).toJson(QJsonDocument::Compact),
            tok);
        QCOMPARE(QJsonDocument::fromJson(bodyFallbackAttempt.second).object().value("error").toObject().value("message").toString(),
                 QStringLiteral("mcp_session_required"));

        // Session 1 creates a task; Session 1 lists it while Session 2 sees ZERO tasks and cannot read it!
        const auto s1TaskResp = postJsonSync(
            nam,
            mcpUrl,
            QJsonDocument(QJsonObject{
                {QStringLiteral("jsonrpc"), QStringLiteral("2.0")},
                {QStringLiteral("id"), 5},
                {QStringLiteral("method"), QStringLiteral("tools/call")},
                {QStringLiteral("params"), QJsonObject{
                    {QStringLiteral("name"), QStringLiteral("bezz_get_state")},
                    {QStringLiteral("arguments"), QJsonObject{}},
                    {QStringLiteral("task"), QJsonObject{{QStringLiteral("ttl"), 60000}}},
                }},
            }).toJson(QJsonDocument::Compact),
            tok,
            sid1);
        QCOMPARE(s1TaskResp.first, 200);
        const QString s1TaskId = QJsonDocument::fromJson(s1TaskResp.second).object()
                                     .value("result").toObject().value("task").toObject().value("taskId").toString();
        QVERIFY(s1TaskId.startsWith(QStringLiteral("tsk_")));

        const auto s1TasksList = postJsonSync(
            nam, mcpUrl, R"({"jsonrpc":"2.0","id":6,"method":"tasks/list","params":{}})", tok, sid1);
        QCOMPARE(QJsonDocument::fromJson(s1TasksList.second).object().value("result").toObject().value("tasks").toArray().size(), 1);

        const auto s2TasksList = postJsonSync(
            nam, mcpUrl, R"({"jsonrpc":"2.0","id":7,"method":"tasks/list","params":{}})", tok, sid2);
        QCOMPARE(QJsonDocument::fromJson(s2TasksList.second).object().value("result").toObject().value("tasks").toArray().size(), 0);

        const auto s2TaskProbe = postJsonSync(
            nam,
            mcpUrl,
            QJsonDocument(QJsonObject{
                {QStringLiteral("jsonrpc"), QStringLiteral("2.0")},
                {QStringLiteral("id"), 8},
                {QStringLiteral("method"), QStringLiteral("tasks/get")},
                {QStringLiteral("params"), QJsonObject{{QStringLiteral("taskId"), s1TaskId}}},
            }).toJson(QJsonDocument::Compact),
            tok,
            sid2);
        QCOMPARE(QJsonDocument::fromJson(s2TaskProbe.second).object().value("error").toObject().value("message").toString(),
                 QStringLiteral("task_not_found"));

        // 4. Supplying a RuntimeGrant on tools/call AFTER 2025-11-25 initialize MUST NOT cause mcp_session_caller_mismatch!
        MintRuntimeGrantRequest readReq;
        readReq.issuerKind = QStringLiteral("omarchy-rocks");
        readReq.subjectId = QStringLiteral("mcp.sock");
        readReq.missionId = QStringLiteral("http-session-grant");
        readReq.capabilities = {QStringLiteral("mcp:read")};
        const auto readGrant = daemon.grantStore().mintLocalGrant(readReq, daemon.receiptSigner());
        QVERIFY(readGrant.has_value());

        const auto grantedHttpCall = postJsonSync(
            nam,
            mcpUrl,
            QJsonDocument(QJsonObject{
                {QStringLiteral("jsonrpc"), QStringLiteral("2.0")},
                {QStringLiteral("id"), 9},
                {QStringLiteral("method"), QStringLiteral("tools/call")},
                {QStringLiteral("params"), QJsonObject{
                    {QStringLiteral("name"), QStringLiteral("bezz_get_state")},
                    {QStringLiteral("arguments"), QJsonObject{}},
                    {QStringLiteral("_meta"), QJsonObject{{QStringLiteral("omarchy.dev/runtimeGrant"), readGrant->toJson()}}},
                }},
            }).toJson(QJsonDocument::Compact),
            tok,
            sid1);
        QCOMPARE(grantedHttpCall.first, 200);
        const QJsonObject grantedHttpObj = QJsonDocument::fromJson(grantedHttpCall.second).object();
        QVERIFY2(!grantedHttpObj.contains("error"), qPrintable(QString::fromUtf8(grantedHttpCall.second)));

        // 5. DELETE /mcp terminates session cleanly (400 missing id, 404 unknown id, 200 ok, then unknown_mcp_session).
        const auto delMissing = deleteJsonSync(nam, mcpUrl, tok);
        QCOMPARE(delMissing.first, 400);
        QCOMPARE(QJsonDocument::fromJson(delMissing.second).object().value("error").toString(),
                 QStringLiteral("missing_mcp_session_id"));

        const auto delUnknown = deleteJsonSync(nam, mcpUrl, tok, QStringLiteral("mcp25_nonexistent"));
        QCOMPARE(delUnknown.first, 404);
        QCOMPARE(QJsonDocument::fromJson(delUnknown.second).object().value("error").toString(),
                 QStringLiteral("unknown_mcp_session"));

        const auto delOk = deleteJsonSync(nam, mcpUrl, tok, sid1);
        QCOMPARE(delOk.first, 200);
        QVERIFY(QJsonDocument::fromJson(delOk.second).object().value("session_terminated").toBool());

        const auto afterDelete = postJsonSync(
            nam, mcpUrl, R"({"jsonrpc":"2.0","id":10,"method":"tools/list","params":{}})", tok, sid1);
        QCOMPARE(QJsonDocument::fromJson(afterDelete.second).object().value("error").toObject().value("message").toString(),
                 QStringLiteral("unknown_mcp_session"));
        const auto delReplay = deleteJsonSync(nam, mcpUrl, tok, sid1);
        QCOMPARE(delReplay.first, 404);

        // 6. Overload guard returns HTTP 503 Service Unavailable with Retry-After: 1.
        std::vector<std::unique_ptr<QTcpSocket>> heldSockets;
        const quint16 port = daemon.loopbackHttpPort();
        for (int i = 0; i < 32; ++i) {
            auto s = std::make_unique<QTcpSocket>();
            s->connectToHost(QHostAddress::LocalHost, port);
            QVERIFY(s->waitForConnected(2000));
            heldSockets.push_back(std::move(s));
        }
        QTRY_VERIFY_WITH_TIMEOUT(
            daemon.m_loopbackHttpServer && daemon.m_loopbackHttpServer->findChildren<QTcpSocket *>().size() >= 32,
            3000);

        QTcpSocket overloadSock;
        overloadSock.connectToHost(QHostAddress::LocalHost, port);
        QVERIFY(overloadSock.waitForConnected(2000));
        QByteArray overloadResp;
        QTRY_VERIFY_WITH_TIMEOUT(([&]() {
            if (overloadSock.bytesAvailable() > 0 || overloadSock.waitForReadyRead(50))
                overloadResp.append(overloadSock.readAll());
            return overloadResp.contains("\r\n\r\n") && overloadResp.contains("service_unavailable");
        }()), 3000);
        QVERIFY(overloadResp.startsWith("HTTP/1.1 503 Service Unavailable\r\n"));
        QVERIFY(overloadResp.toLower().contains("\r\nretry-after: 1\r\n"));
        overloadSock.close();
        for (auto &s : heldSockets)
            s->close();
        heldSockets.clear();
        QTest::qWait(20);
        daemon.stop();
    }

    void afUnixSessionTighteningAndRuntimeGrantToolCall() {
        using namespace OmarchyKit::AgentMesh;
        using namespace OmarchyKit::Core;

        QTemporaryDir root;
        QVERIFY(root.isValid());
        Backend backend(root.filePath("cfg"));
        backend.seedDefaultSmartChannelsIfMissing();
        BezzController bezz(&backend, root.filePath("state"), root.filePath("data"), true, false);

        omarchy::daemon::RocksDaemon daemon;
        omarchy::daemon::RocksDaemonOptions opts;
        opts.runtimeDir = root.filePath("rt");
        opts.stateDir = root.filePath("state");
        opts.dataDir = root.filePath("data");
        opts.configDir = root.filePath("cfg");
        opts.agentsDir = root.filePath("agents.d");
        opts.lockDir = root.filePath("lock.d");
        opts.startLoopbackHttp = false;
        QString startErr;
        QVERIFY2(daemon.start(opts, &startErr), qPrintable(startErr));
        bezz.registerToolsInto(daemon.mcpServer(), &daemon.actionGate());

        PeerProvenance callerA = PeerProvenance::inspectPid(::getpid(), ::geteuid(), -1, ::getgid(), true);
        callerA.verified = true;
        callerA.isTrustedUiScope = false;

        PeerProvenance callerB = callerA;
        callerB.pid = ::getpid() + 2000;

        // 1. 2025-11-25 AF_UNIX initialize binds to callerA PID, then RuntimeGrant tools/call MUST NOT hit mcp_session_caller_mismatch!
        const QJsonObject initA = daemon.dispatchMcpRpc(
            QJsonObject{
                {QStringLiteral("jsonrpc"), QStringLiteral("2.0")},
                {QStringLiteral("id"), 1},
                {QStringLiteral("method"), QStringLiteral("initialize")},
                {QStringLiteral("params"), QJsonObject{{QStringLiteral("protocolVersion"), QStringLiteral("2025-11-25")}}},
            },
            callerA);
        const QString sidA = initA.value("result").toObject().value("sessionId").toString();
        QVERIFY(sidA.startsWith(QStringLiteral("mcp25_")));

        MintRuntimeGrantRequest readReq;
        readReq.issuerKind = QStringLiteral("omarchy-rocks");
        readReq.subjectId = QStringLiteral("mcp.sock");
        readReq.missionId = QStringLiteral("unix-session-grant");
        readReq.capabilities = {QStringLiteral("mcp:read")};
        const auto readGrant = daemon.grantStore().mintLocalGrant(readReq, daemon.receiptSigner());
        QVERIFY(readGrant.has_value());

        const QJsonObject grantedRead = daemon.dispatchMcpRpc(
            QJsonObject{
                {QStringLiteral("jsonrpc"), QStringLiteral("2.0")},
                {QStringLiteral("id"), 2},
                {QStringLiteral("method"), QStringLiteral("tools/call")},
                {QStringLiteral("params"), QJsonObject{
                    {QStringLiteral("name"), QStringLiteral("bezz_get_state")},
                    {QStringLiteral("arguments"), QJsonObject{}},
                    {QStringLiteral("_meta"), QJsonObject{
                        {QStringLiteral("sessionId"), sidA},
                        {QStringLiteral("omarchy.dev/runtimeGrant"), readGrant->toJson()},
                    }},
                }},
            },
            callerA);
        QVERIFY2(!grantedRead.contains("error"), qPrintable(QString::fromUtf8(QJsonDocument(grantedRead).toJson())));

        const QJsonObject grantedWriteDenied = daemon.dispatchMcpRpc(
            QJsonObject{
                {QStringLiteral("jsonrpc"), QStringLiteral("2.0")},
                {QStringLiteral("id"), 3},
                {QStringLiteral("method"), QStringLiteral("tools/call")},
                {QStringLiteral("params"), QJsonObject{
                    {QStringLiteral("name"), QStringLiteral("bezz_set_volume")},
                    {QStringLiteral("arguments"), QJsonObject{{QStringLiteral("volume"), 0.4}}},
                    {QStringLiteral("_meta"), QJsonObject{
                        {QStringLiteral("sessionId"), sidA},
                        {QStringLiteral("omarchy.dev/runtimeGrant"), readGrant->toJson()},
                    }},
                }},
            },
            callerA);
        QCOMPARE(grantedWriteDenied.value("error").toObject().value("message").toString(),
                 QStringLiteral("runtime_grant_capability_denied"));

        // 2. params["sessionId"] fallback MUST NOT be honored over AF_UNIX!
        const QJsonObject paramsSessIgnored = daemon.dispatchMcpRpc(
            QJsonObject{
                {QStringLiteral("jsonrpc"), QStringLiteral("2.0")},
                {QStringLiteral("id"), 4},
                {QStringLiteral("method"), QStringLiteral("tools/list")},
                {QStringLiteral("params"), QJsonObject{{QStringLiteral("sessionId"), sidA}}},
            },
            callerA);
        QCOMPARE(paramsSessIgnored.value("error").toObject().value("message").toString(),
                 QStringLiteral("mcp_session_required"));

        // 3. Cross-caller probing of sidA from callerB returns unknown_mcp_session (no existence oracle!).
        const QJsonObject probeExisting = daemon.dispatchMcpRpc(
            QJsonObject{
                {QStringLiteral("jsonrpc"), QStringLiteral("2.0")},
                {QStringLiteral("id"), 5},
                {QStringLiteral("method"), QStringLiteral("tools/list")},
                {QStringLiteral("params"), QJsonObject{{QStringLiteral("_meta"), QJsonObject{{QStringLiteral("sessionId"), sidA}}}}},
            },
            callerB);
        const QJsonObject probeMissing = daemon.dispatchMcpRpc(
            QJsonObject{
                {QStringLiteral("jsonrpc"), QStringLiteral("2.0")},
                {QStringLiteral("id"), 6},
                {QStringLiteral("method"), QStringLiteral("tools/list")},
                {QStringLiteral("params"), QJsonObject{{QStringLiteral("_meta"), QJsonObject{{QStringLiteral("sessionId"), QStringLiteral("mcp25_doesnotexist")}}}}},
            },
            callerB);
        QCOMPARE(probeExisting.value("error").toObject().value("message").toString(), QStringLiteral("unknown_mcp_session"));
        QCOMPARE(probeMissing.value("error").toObject().value("message").toString(), QStringLiteral("unknown_mcp_session"));

        // 4. Sandboxed & browser peers cannot probe tasks/resources or use sessionId fallback.
        PeerProvenance sandboxPeer = callerA;
        sandboxPeer.isSandboxProcess = true;
        const QJsonObject sandboxTasks = daemon.dispatchMcpRpc(
            QJsonObject{
                {QStringLiteral("jsonrpc"), QStringLiteral("2.0")},
                {QStringLiteral("id"), 7},
                {QStringLiteral("method"), QStringLiteral("tasks/list")},
                {QStringLiteral("params"), QJsonObject{{QStringLiteral("_meta"), QJsonObject{{QString::fromLatin1(kMcpMetaProtocolVersion), QString::fromLatin1(kMcpVersion2026)}}}}},
            },
            sandboxPeer);
        QCOMPARE(sandboxTasks.value("error").toObject().value("code").toInt(), kJsonRpcAccessDenied);
        daemon.stop();
    }

    void mergePlaylistsExceptionGateRedemptionAndBridgeNotifications() {
        using namespace OmarchyKit::AgentMesh;
        using namespace OmarchyKit::Core;

        QTemporaryDir root;
        QVERIFY(root.isValid());
        Backend backend(root.filePath("cfg"));
        backend.seedDefaultSmartChannelsIfMissing();
        BezzController bezz(&backend, root.filePath("state"), root.filePath("data"), true, false);
        bezz.setDrivingMode(QStringLiteral("autopilot"));

        auto makeSmart = [&](const QString &title, const QString &idTag) {
            SmartChannel sc;
            sc.title = title;
            sc.query = title.toLower();
            MediaItem mi;
            mi.id = idTag;
            mi.connector = QStringLiteral("archive");
            mi.title = QStringLiteral("Track ") + idTag;
            mi.durationSec = 45;
            mi.sourceUri = QStringLiteral("https://archive.org/details/") + idTag;
            mi.playableUrl = QStringLiteral("https://archive.org/download/") + idTag + QStringLiteral("/clip.mp4");
            sc.items = {mi};
            return backend.saveSmartChannel(sc);
        };

        const QString srcKeepId = makeSmart(QStringLiteral("Keep Source"), QStringLiteral("keep1"));
        const QString srcDelId = makeSmart(QStringLiteral("Delete Source"), QStringLiteral("del1"));
        const QString dstId = makeSmart(QStringLiteral("Target Crate"), QStringLiteral("dst1"));
        const QString otherDstId = makeSmart(QStringLiteral("Decoy Crate"), QStringLiteral("decoy1"));

        // 1. executeDeferredGateTool defaults removeSource to false (matching everywhere else).
        const QJsonObject defMerge = bezz.executeDeferredGateTool(
            QStringLiteral("bezz_merge_playlists"),
            QJsonObject{{QStringLiteral("sourceChannelId"), srcKeepId}, {QStringLiteral("targetChannelId"), dstId}});
        QVERIFY(defMerge.value("ok").toBool());
        QVERIFY(backend.findSmartChannel(srcKeepId) != nullptr);
        QCOMPARE(backend.findSmartChannel(dstId)->items.size(), 2);

        // 2. Trusted UI ExceptionGate approval redeems on MCP retry for bezz_merge_playlists(removeSource=true)!
        omarchy::daemon::RocksDaemon daemon;
        omarchy::daemon::RocksDaemonOptions opts;
        opts.runtimeDir = root.filePath("rt");
        opts.stateDir = root.filePath("state");
        opts.dataDir = root.filePath("data");
        opts.configDir = root.filePath("cfg");
        opts.agentsDir = root.filePath("agents.d");
        opts.lockDir = root.filePath("lock.d");
        opts.startLoopbackHttp = false;
        QString startErr;
        QVERIFY2(daemon.start(opts, &startErr), qPrintable(startErr));
        bezz.registerToolsInto(daemon.mcpServer(), &daemon.actionGate());

        PeerProvenance callerA = PeerProvenance::inspectPid(::getpid(), ::geteuid(), -1, ::getgid(), true);
        callerA.verified = true;
        callerA.isTrustedUiScope = false;

        const QJsonObject mergeArgs{
            {QStringLiteral("sourceChannelId"), srcDelId},
            {QStringLiteral("targetChannelId"), dstId},
            {QStringLiteral("removeSource"), true},
            {QStringLiteral("confirmed"), true},
        };
        const QJsonObject gatedResp = daemon.dispatchMcpRpc(
            QJsonObject{
                {QStringLiteral("jsonrpc"), QStringLiteral("2.0")},
                {QStringLiteral("id"), 1},
                {QStringLiteral("method"), QStringLiteral("tools/call")},
                {QStringLiteral("params"), QJsonObject{
                    {QStringLiteral("name"), QStringLiteral("bezz_merge_playlists")},
                    {QStringLiteral("arguments"), mergeArgs},
                    {QStringLiteral("_meta"), QJsonObject{{QString::fromLatin1(kMcpMetaProtocolVersion), QString::fromLatin1(kMcpVersion2026)}}},
                }},
            },
            callerA);
        QVERIFY(gatedResp.value("result").toObject().value("isError").toBool());
        const QJsonObject gatedPayload = QJsonDocument::fromJson(
            gatedResp.value("result").toObject().value("content").toArray().first().toObject().value("text").toString().toUtf8()).object();
        const QString cid = gatedPayload.value("challenge_id").toString();
        QVERIFY(cid.startsWith(QStringLiteral("eg_")));

        const auto fullCh = daemon.actionGate().getChallenge(cid);
        QVERIFY(fullCh.has_value());
        QTest::qWait(430);
        PeerProvenance trustedUi = callerA;
        trustedUi.isTrustedUiScope = true;
        const GateVerdict approved = daemon.actionGate().resolveExceptionGate(
            cid, fullCh->nonce, GateResolutionAction::Approve, trustedUi);
        QVERIFY(approved.allowed);
        QVERIFY(backend.findSmartChannel(srcDelId) != nullptr);

        // Retry WITHOUT challenge ID still fails; retry WITH tampered args fails proposalDigest check!
        const QJsonObject tamperedArgs{
            {QStringLiteral("sourceChannelId"), srcDelId},
            {QStringLiteral("targetChannelId"), otherDstId},
            {QStringLiteral("removeSource"), true},
            {QStringLiteral("confirmed"), true},
        };
        const QJsonObject tamperedRetry = daemon.dispatchMcpRpc(
            QJsonObject{
                {QStringLiteral("jsonrpc"), QStringLiteral("2.0")},
                {QStringLiteral("id"), 2},
                {QStringLiteral("method"), QStringLiteral("tools/call")},
                {QStringLiteral("params"), QJsonObject{
                    {QStringLiteral("name"), QStringLiteral("bezz_merge_playlists")},
                    {QStringLiteral("arguments"), tamperedArgs},
                    {QStringLiteral("_meta"), QJsonObject{
                        {QString::fromLatin1(kMcpMetaProtocolVersion), QString::fromLatin1(kMcpVersion2026)},
                        {QStringLiteral("io.omarchy/exceptionGateChallengeId"), cid},
                    }},
                }},
            },
            callerA);
        QVERIFY(tamperedRetry.value("result").toObject().value("isError").toBool());
        QVERIFY(backend.findSmartChannel(srcDelId) != nullptr);

        // Retry WITH exact approved args + _meta["io.omarchy/exceptionGateChallengeId"] redeems & removes source!
        const QJsonObject validRetry = daemon.dispatchMcpRpc(
            QJsonObject{
                {QStringLiteral("jsonrpc"), QStringLiteral("2.0")},
                {QStringLiteral("id"), 3},
                {QStringLiteral("method"), QStringLiteral("tools/call")},
                {QStringLiteral("params"), QJsonObject{
                    {QStringLiteral("name"), QStringLiteral("bezz_merge_playlists")},
                    {QStringLiteral("arguments"), mergeArgs},
                    {QStringLiteral("_meta"), QJsonObject{
                        {QString::fromLatin1(kMcpMetaProtocolVersion), QString::fromLatin1(kMcpVersion2026)},
                        {QStringLiteral("io.omarchy/exceptionGateChallengeId"), cid},
                    }},
                }},
            },
            callerA);
        QVERIFY(!validRetry.value("result").toObject().value("isError").toBool());
        const QJsonObject validPayload = QJsonDocument::fromJson(
            validRetry.value("result").toObject().value("content").toArray().first().toObject().value("text").toString().toUtf8()).object();
        QVERIFY(validPayload.value("ok").toBool());
        QVERIFY(backend.findSmartChannel(srcDelId) == nullptr);
        QCOMPARE(backend.findSmartChannel(dstId)->items.size(), 3);

        // Single-use replay of consumed cid MUST fail!
        const QJsonObject replayRetry = daemon.dispatchMcpRpc(
            QJsonObject{
                {QStringLiteral("jsonrpc"), QStringLiteral("2.0")},
                {QStringLiteral("id"), 4},
                {QStringLiteral("method"), QStringLiteral("tools/call")},
                {QStringLiteral("params"), QJsonObject{
                    {QStringLiteral("name"), QStringLiteral("bezz_merge_playlists")},
                    {QStringLiteral("arguments"), mergeArgs},
                    {QStringLiteral("_meta"), QJsonObject{
                        {QString::fromLatin1(kMcpMetaProtocolVersion), QString::fromLatin1(kMcpVersion2026)},
                        {QStringLiteral("io.omarchy/exceptionGateChallengeId"), cid},
                    }},
                }},
            },
            callerA);
        QVERIFY(replayRetry.value("result").toObject().value("isError").toBool());
        daemon.stop();

        // 2b. Standalone McpLoopbackServer::handleJsonRpcAsync ALSO redeems _meta["io.omarchy/exceptionGateChallengeId"].
        {
            ActionGate localGate;
            McpLoopbackServer loopback(::AppIdentity{}, root.filePath("lb-st"), root.filePath("lb-dt"));
            loopback.setActionGate(&localGate);
            loopback.setTools(BezzController::mcpToolSpecs());
            bool handlerInvoked = false;
            loopback.setAsyncToolHandler([&handlerInvoked](const QString &, const QJsonObject &, McpLoopbackServer::ToolResponder respond) {
                handlerInvoked = true;
                respond(QJsonObject{{QStringLiteral("ok"), true}});
            });
            const QJsonObject lbArgs{
                {QStringLiteral("sourceChannelId"), QStringLiteral("s1")},
                {QStringLiteral("targetChannelId"), QStringLiteral("t1")},
                {QStringLiteral("removeSource"), true},
            };
            McpRequestContext lbCtx;
            lbCtx.protocolVersion = QString::fromLatin1(kMcpVersion2026);
            lbCtx.callerId = QStringLiteral("lb-caller");
            lbCtx.provenance = callerA;

            QJsonObject firstResp;
            loopback.handleJsonRpcAsync(
                QJsonObject{
                    {QStringLiteral("jsonrpc"), QStringLiteral("2.0")},
                    {QStringLiteral("id"), 10},
                    {QStringLiteral("method"), QStringLiteral("tools/call")},
                    {QStringLiteral("params"), QJsonObject{{QStringLiteral("name"), QStringLiteral("bezz_merge_playlists")}, {QStringLiteral("arguments"), lbArgs}}},
                },
                lbCtx,
                [&firstResp](const QJsonObject &r) { firstResp = r; });
            QVERIFY(!handlerInvoked);
            const QJsonObject firstPayload = QJsonDocument::fromJson(
                firstResp.value("result").toObject().value("content").toArray().first().toObject().value("text").toString().toUtf8()).object();
            const QString lbCid = firstPayload.value("challenge_id").toString();
            QVERIFY(lbCid.startsWith(QStringLiteral("eg_")));
            const auto lbCh = localGate.getChallenge(lbCid);
            QVERIFY(lbCh.has_value());
            QTest::qWait(430);
            QVERIFY(localGate.resolveExceptionGate(lbCid, lbCh->nonce, GateResolutionAction::Approve, trustedUi).allowed);

            QJsonObject retryResp;
            loopback.handleJsonRpcAsync(
                QJsonObject{
                    {QStringLiteral("jsonrpc"), QStringLiteral("2.0")},
                    {QStringLiteral("id"), 11},
                    {QStringLiteral("method"), QStringLiteral("tools/call")},
                    {QStringLiteral("params"), QJsonObject{
                        {QStringLiteral("name"), QStringLiteral("bezz_merge_playlists")},
                        {QStringLiteral("arguments"), lbArgs},
                        {QStringLiteral("_meta"), QJsonObject{{QStringLiteral("io.omarchy/exceptionGateChallengeId"), lbCid}}},
                    }},
                },
                lbCtx,
                [&retryResp](const QJsonObject &r) { retryResp = r; });
            QVERIFY(handlerInvoked);
            QVERIFY(!retryResp.value("result").toObject().value("isError").toBool());
        }

        // 3. Stdio `--mcp-bridge` forwards intermediate notifications/* without desyncing response IDs!
        const QString mockSock = root.filePath("mock-mcp.sock");
        QLocalServer mockServer;
        mockServer.setSocketOptions(QLocalServer::UserAccessOption);
        QVERIFY(mockServer.listen(mockSock));
        QCOMPARE(::chmod(QFile::encodeName(mockSock).constData(), 0600), 0);
        QObject::connect(&mockServer, &QLocalServer::newConnection, &mockServer, [&mockServer] {
            while (QLocalSocket *c = mockServer.nextPendingConnection()) {
                auto buf = std::make_shared<QByteArray>();
                QObject::connect(c, &QLocalSocket::readyRead, c, [c, buf] {
                    buf->append(c->readAll());
                    while (true) {
                        const qsizetype nl = buf->indexOf('\n');
                        if (nl < 0)
                            break;
                        const QByteArray line = buf->left(nl).trimmed();
                        buf->remove(0, nl + 1);
                        if (line.isEmpty())
                            continue;
                        const QJsonObject req = QJsonDocument::fromJson(line).object();
                        const int id = req.value(QStringLiteral("id")).toInt(-1);
                        const QString method = req.value(QStringLiteral("method")).toString();
                        if (method == QLatin1String("initialize")) {
                            c->write(QJsonDocument(QJsonObject{
                                {QStringLiteral("jsonrpc"), QStringLiteral("2.0")},
                                {QStringLiteral("id"), id},
                                {QStringLiteral("result"), QJsonObject{{QStringLiteral("protocolVersion"), QStringLiteral("2026-07-28")}}},
                            }).toJson(QJsonDocument::Compact) + '\n');
                        } else if (id == 2) {
                            // Emit a non-JSON line (MUST be suppressed) + progress notification BEFORE id=2 response!
                            c->write("GARBAGE_NOT_JSON_FRAME\n");
                            c->write(R"({"jsonrpc":"2.0","method":"notifications/progress","params":{"progressToken":"p1","progress":50,"total":100}})" "\n");
                            c->write(QJsonDocument(QJsonObject{
                                {QStringLiteral("jsonrpc"), QStringLiteral("2.0")},
                                {QStringLiteral("id"), 2},
                                {QStringLiteral("result"), QJsonObject{{QStringLiteral("ok"), true}, {QStringLiteral("step"), QStringLiteral("done")}}},
                            }).toJson(QJsonDocument::Compact) + '\n');
                        } else if (id == 99) {
                            // Simulate abrupt daemon/socket disconnect mid-request without replying.
                            c->disconnectFromServer();
                            return;
                        } else {
                            c->write(QJsonDocument(QJsonObject{
                                {QStringLiteral("jsonrpc"), QStringLiteral("2.0")},
                                {QStringLiteral("id"), id},
                                {QStringLiteral("result"), QJsonObject{{QStringLiteral("tools"), QJsonArray{}}}},
                            }).toJson(QJsonDocument::Compact) + '\n');
                        }
                        c->flush();
                    }
                });
                QObject::connect(c, &QLocalSocket::disconnected, c, &QObject::deleteLater);
            }
        });

        {
            QProcess bridge;
            QProcessEnvironment env = QProcessEnvironment::systemEnvironment();
            env.insert(QStringLiteral("OMARCHY_ROCKS_MCP_SOCK"), mockSock);
            env.remove(QStringLiteral("OMARCHY_RUNTIME_GRANT"));
            env.remove(QStringLiteral("REQUIRE_RUNTIME_GRANT"));
            env.remove(QStringLiteral("OMARCHY_ROCKS_REQUIRE_RUNTIME_GRANT"));
            bridge.setProcessEnvironment(env);
            bridge.start(QString::fromUtf8(OMARCHY_ROCKS_TEST_BIN), {QStringLiteral("--mcp-bridge")});
            QVERIFY(bridge.waitForStarted(3000));
            bridge.write(
                R"({"jsonrpc":"2.0","id":1,"method":"initialize","params":{"protocolVersion":"2026-07-28"}})" "\n"
                R"({"jsonrpc":"2.0","id":{"bad":1},"method":"tools/list","params":{}})" "\n"
                R"({"jsonrpc":"2.0","id":2,"method":"tools/call","params":{"name":"bezz_get_state","arguments":{}}})" "\n"
                R"({"jsonrpc":"2.0","id":3,"method":"tools/list","params":{}})" "\n");
            bridge.closeWriteChannel();
            QTRY_COMPARE_WITH_TIMEOUT(bridge.state(), QProcess::NotRunning, 5000);
            QCOMPARE(bridge.exitCode(), 0);
            const QByteArray rawStdout = bridge.readAllStandardOutput();
            QVERIFY(!rawStdout.contains("GARBAGE_NOT_JSON_FRAME"));
            const QList<QByteArray> outLines = rawStdout.trimmed().split('\n');
            QCOMPARE(outLines.size(), 5);
            QCOMPARE(QJsonDocument::fromJson(outLines.at(0)).object().value("id").toInt(), 1);
            QCOMPARE(QJsonDocument::fromJson(outLines.at(1)).object().value("error").toObject().value("code").toInt(),
                     kJsonRpcInvalidRequest);
            QCOMPARE(QJsonDocument::fromJson(outLines.at(2)).object().value("method").toString(),
                     QStringLiteral("notifications/progress"));
            QCOMPARE(QJsonDocument::fromJson(outLines.at(3)).object().value("id").toInt(), 2);
            QCOMPARE(QJsonDocument::fromJson(outLines.at(4)).object().value("id").toInt(), 3);
        }

        // 3b. Dead mcp.sock emits clean JSON-RPC -32000 error for expectedId and exits 1.
        {
            QProcess deadBridge;
            QProcessEnvironment env = QProcessEnvironment::systemEnvironment();
            env.insert(QStringLiteral("OMARCHY_ROCKS_MCP_SOCK"), mockSock);
            env.remove(QStringLiteral("OMARCHY_RUNTIME_GRANT"));
            env.remove(QStringLiteral("REQUIRE_RUNTIME_GRANT"));
            env.remove(QStringLiteral("OMARCHY_ROCKS_REQUIRE_RUNTIME_GRANT"));
            deadBridge.setProcessEnvironment(env);
            deadBridge.start(QString::fromUtf8(OMARCHY_ROCKS_TEST_BIN), {QStringLiteral("--mcp-bridge")});
            QVERIFY(deadBridge.waitForStarted(3000));
            deadBridge.write(R"({"jsonrpc":"2.0","id":99,"method":"tools/list","params":{}})" "\n");
            deadBridge.closeWriteChannel();
            QTRY_COMPARE_WITH_TIMEOUT(deadBridge.state(), QProcess::NotRunning, 5000);
            QCOMPARE(deadBridge.exitCode(), 1);
            const QJsonObject deadErr = QJsonDocument::fromJson(deadBridge.readAllStandardOutput().trimmed()).object();
            QCOMPARE(deadErr.value("id").toInt(), 99);
            QCOMPARE(deadErr.value("error").toObject().value("code").toInt(), -32000);
        }

        // 3c. Oversized stdin frame (> kDefaultMaxJsonRpcFrameBytes) emits -32600 and exits 1 without OOM.
        {
            QProcess bigBridge;
            QProcessEnvironment env = QProcessEnvironment::systemEnvironment();
            env.insert(QStringLiteral("OMARCHY_ROCKS_MCP_SOCK"), mockSock);
            env.remove(QStringLiteral("OMARCHY_RUNTIME_GRANT"));
            env.remove(QStringLiteral("REQUIRE_RUNTIME_GRANT"));
            env.remove(QStringLiteral("OMARCHY_ROCKS_REQUIRE_RUNTIME_GRANT"));
            bigBridge.setProcessEnvironment(env);
            bigBridge.start(QString::fromUtf8(OMARCHY_ROCKS_TEST_BIN), {QStringLiteral("--mcp-bridge")});
            QVERIFY(bigBridge.waitForStarted(3000));
            const QByteArray huge = QByteArray(kDefaultMaxJsonRpcFrameBytes + 128, 'a') + '\n';
            bigBridge.write(huge);
            bigBridge.closeWriteChannel();
            QTRY_COMPARE_WITH_TIMEOUT(bigBridge.state(), QProcess::NotRunning, 5000);
            QCOMPARE(bigBridge.exitCode(), 1);
            const QJsonObject bigErr = QJsonDocument::fromJson(bigBridge.readAllStandardOutput().trimmed()).object();
            QCOMPARE(bigErr.value("error").toObject().value("code").toInt(), kJsonRpcInvalidRequest);
        }
        mockServer.close();

        // 4. --mcp-bridge fails closed when mcp.sock is absent and REQUIRE_RUNTIME_GRANT=1 is set.
        for (const QString &envName : {QStringLiteral("REQUIRE_RUNTIME_GRANT"), QStringLiteral("OMARCHY_ROCKS_REQUIRE_RUNTIME_GRANT")}) {
            QProcess failBridge;
            QProcessEnvironment env = QProcessEnvironment::systemEnvironment();
            env.insert(QStringLiteral("OMARCHY_ROCKS_MCP_SOCK"), root.filePath("absent-mcp.sock"));
            env.remove(QStringLiteral("REQUIRE_RUNTIME_GRANT"));
            env.remove(QStringLiteral("OMARCHY_ROCKS_REQUIRE_RUNTIME_GRANT"));
            env.remove(QStringLiteral("AIMVC_REQUIRE_RUNTIME_GRANT"));
            env.remove(QStringLiteral("OMARCHYTV_REQUIRE_RUNTIME_GRANT"));
            env.insert(envName, QStringLiteral("1"));
            failBridge.setProcessEnvironment(env);
            failBridge.start(QString::fromUtf8(OMARCHY_ROCKS_TEST_BIN), {QStringLiteral("--mcp-bridge")});
            QVERIFY(failBridge.waitForFinished(5000));
            QCOMPARE(failBridge.exitCode(), 1);
        }
    }

    void shareVaultSelectionShieldAndBezzGates() {
        QTemporaryDir tmp;
        QVERIFY(tmp.isValid());
        const QString vaultRoot = tmp.filePath(QStringLiteral("vault"));
        QDir().mkpath(vaultRoot);
        const QString clipA = vaultRoot + QStringLiteral("/clip_a.mp4");
        const QString clipB = vaultRoot + QStringLiteral("/clip_b.mp4");
        for (const QString &p : {clipA, clipB}) {
            QFile f(p);
            QVERIFY(f.open(QIODevice::WriteOnly));
            f.write("dummy-mp4-data");
            f.close();
        }
        const QJsonObject reg{
            {QStringLiteral("updatedAt"), QStringLiteral("2026-12-14T00:00:00Z")},
            {QStringLiteral("videos"), QJsonArray{
                QJsonObject{{QStringLiteral("id"), QStringLiteral("v1")}, {QStringLiteral("sha256"), QStringLiteral("aaa")},
                            {QStringLiteral("title"), QStringLiteral("Clip A")}, {QStringLiteral("vaultPath"), clipA},
                            {QStringLiteral("filePath"), clipA}, {QStringLiteral("ocmeStatus"), QStringLiteral("not_uploaded")}},
                QJsonObject{{QStringLiteral("id"), QStringLiteral("v2")}, {QStringLiteral("sha256"), QStringLiteral("bbb")},
                            {QStringLiteral("title"), QStringLiteral("Clip B")}, {QStringLiteral("vaultPath"), clipB},
                            {QStringLiteral("filePath"), clipB}, {QStringLiteral("ocmeStatus"), QStringLiteral("not_uploaded")}},
            }},
        };
        {
            QFile rf(vaultRoot + QStringLiteral("/vault-registry.json"));
            QVERIFY(rf.open(QIODevice::WriteOnly));
            rf.write(QJsonDocument(reg).toJson());
        }

        const QByteArray prevVaultEnv = qgetenv("OMARCHY_VAULT_ROOT");
        qputenv("OMARCHY_VAULT_ROOT", vaultRoot.toUtf8());
        auto restoreEnv = qScopeGuard([&]() {
            if (prevVaultEnv.isNull())
                qunsetenv("OMARCHY_VAULT_ROOT");
            else
                qputenv("OMARCHY_VAULT_ROOT", prevVaultEnv);
        });

        LocalVaultManager vault(nullptr);
        QCOMPARE(vault.totalCount(), 2);
        QCOMPARE(vault.selectedCount(), 0);

        vault.toggleSelect(clipA);
        QCOMPARE(vault.selectedCount(), 1);
        QVERIFY(vault.isSelected(clipA));
        QVERIFY(!vault.isSelected(clipB));

        // Path confinement: arbitrary files outside vault root or flag-like args MUST be rejected.
        vault.toggleSelect(QStringLiteral("/etc/passwd"));
        vault.toggleSelect(QStringLiteral("--privacy-lock-dir=/tmp"));
        QCOMPARE(vault.selectedCount(), 1);

        vault.selectAllVisible();
        QCOMPARE(vault.selectedCount(), 2);
        QVERIFY(vault.isSelected(clipB));

        // Active local_only Privacy Shield lock must fail-closed before any transfer starts.
        const QString lockDir = tmp.filePath(QStringLiteral("privacy-locks"));
        QDir().mkpath(lockDir);
        ::chmod(lockDir.toUtf8().constData(), 0700);
        vault.setPrivacyLockDir(lockDir);
        QVERIFY(!vault.isPrivacyShieldBlockingEgress());

        OmarchyKit::AgentMesh::PrivacyShieldLock shieldLock(lockDir);
        QString shieldErr;
        QVERIFY2(shieldLock.acquire(QStringLiteral("vault-test-shield"),
                                    QStringLiteral("ctx-vault-test"),
                                    OmarchyKit::Core::PrivacyTier::LocalOnly,
                                    &shieldErr),
                 qPrintable(shieldErr));
        QVERIFY(vault.isPrivacyShieldBlockingEgress());
        QVERIFY(!vault.shareSelectedToCubi(QStringLiteral("dom_test"), QStringLiteral("kid_test")));
        QVERIFY(vault.shareVaultError().contains(QStringLiteral("Privacy Shield"), Qt::CaseInsensitive));
        QVERIFY(!vault.pullFromCubi(QStringLiteral("dom_test")));

        vault.clearSelection();
        QCOMPARE(vault.selectedCount(), 0);

        // Verify ShareVideoSheet defaults to private-by-default (shareWithShowrunners: false).
        QFile sheetFile(QStringLiteral(":/views/ShareVideoSheet.qml"));
        QVERIFY(sheetFile.open(QIODevice::ReadOnly));
        const QString sheetSrc = QString::fromUtf8(sheetFile.readAll());
        QVERIFY(sheetSrc.contains(QStringLiteral("property bool shareWithShowrunners: false")));

        // Verify Bezz MCP tool registry includes bezz_vault_send & bezz_vault_pull,
        // refuses under observe mode (allowSafeWrite), and refuses under Privacy Shield in copilot mode.
        Backend backend;
        BezzController bezz(&backend, tmp.path(), tmp.path(), /*mockHost=*/true, /*startServer=*/false);
        bezz.setVaultManager(&vault);
        bezz.setDrivingMode(QStringLiteral("observe"));
        const QJsonObject observeRes = bezz.invokeMcpTool(
            QStringLiteral("bezz_vault_send"),
            QJsonObject{{QStringLiteral("paths"), QJsonArray{clipA}}, {QStringLiteral("cubiDomainId"), QStringLiteral("dom_test")}});
        QVERIFY(!observeRes.value(QStringLiteral("ok")).toBool());
        QCOMPARE(observeRes.value(QStringLiteral("error")).toString(), QStringLiteral("authority_refused_observe_or_wheel_held"));

        bezz.setDrivingMode(QStringLiteral("codrive"));
        const QJsonObject sendRes = bezz.invokeMcpTool(
            QStringLiteral("bezz_vault_send"),
            QJsonObject{{QStringLiteral("paths"), QJsonArray{clipA}}, {QStringLiteral("cubiDomainId"), QStringLiteral("dom_test")}});
        QVERIFY(!sendRes.value(QStringLiteral("ok")).toBool());
        QCOMPARE(sendRes.value(QStringLiteral("error")).toString(), QStringLiteral("privacy_shield_egress_blocked"));
        shieldLock.release();
        QVERIFY(!vault.isPrivacyShieldBlockingEgress());

        // Verify SQLCipher-encrypted vault-catalog.db contains zero plaintext SQLite header or titles
        QVERIFY(vault.setOcmeStatus(QStringLiteral("aaa"), QStringLiteral("uploaded"), QStringLiteral("did:ocme:content:test1")));
        QFile encDb(vault.encryptedCatalogDbPath());
        QVERIFY(encDb.exists());
        QVERIFY(encDb.open(QIODevice::ReadOnly));
        const QByteArray rawDb = encDb.readAll();
#if OMARCHYKIT_HAS_SQLCIPHER
        QVERIFY(!rawDb.startsWith("SQLite format 3"));
        QVERIFY(!rawDb.contains("Clip A"));
        QVERIFY(!rawDb.contains("clip_a.mp4"));
#else
        QVERIFY(!rawDb.isEmpty());
#endif

        // Verify bezz_search_library returns opaque content_ref handles (zero raw filesystem paths)
        const QJsonObject searchRes = bezz.invokeMcpTool(
            QStringLiteral("bezz_search_library"),
            QJsonObject{{QStringLiteral("query"), QStringLiteral("Clip A")}});
        QVERIFY(searchRes.value(QStringLiteral("ok")).toBool());
        const QJsonArray foundItems = searchRes.value(QStringLiteral("items")).toArray();
        QCOMPARE(foundItems.size(), 1);
        const QJsonObject firstItem = foundItems.first().toObject();
        QVERIFY(firstItem.value(QStringLiteral("content_ref")).toString().startsWith(QStringLiteral("vault_ref:")));
        QVERIFY(!firstItem.contains(QStringLiteral("filePath")));
        QVERIFY(!firstItem.contains(QStringLiteral("vaultPath")));

        // Verify RocksDaemon attaches session TaintLatch and escalates sensitiveReadHint
        // `bezz_search_library` to ExceptionGate after an external open-world tool call.
        QTemporaryDir daemonTmp;
        QVERIFY(daemonTmp.isValid());
        omarchy::daemon::RocksDaemon daemon;
        omarchy::daemon::RocksDaemonOptions opts;
        opts.runtimeDir = daemonTmp.path() + QStringLiteral("/run");
        opts.stateDir = daemonTmp.path() + QStringLiteral("/state");
        opts.dataDir = daemonTmp.path() + QStringLiteral("/data");
        opts.agentsDir = daemonTmp.path() + QStringLiteral("/agents");
        opts.requireRuntimeGrant = false;
        QString dErr;
        QVERIFY2(daemon.start(opts, &dErr), qPrintable(dErr));
        bezz.registerToolsInto(daemon.mcpServer(), &daemon.actionGate());

        OmarchyKit::Core::PeerProvenance peer;
        peer.verified = true;
        peer.uid = ::geteuid();
        peer.pid = ::getpid();
        peer.callerLabel = QStringLiteral("test-gemini-agent");
        const QJsonObject initResp = daemon.dispatchMcpRpc(
            QJsonObject{
                {QStringLiteral("jsonrpc"), QStringLiteral("2.0")},
                {QStringLiteral("id"), 0},
                {QStringLiteral("method"), QStringLiteral("initialize")},
                {QStringLiteral("params"), QJsonObject{
                    {QStringLiteral("protocolVersion"), QStringLiteral("2025-11-25")},
                    {QStringLiteral("clientInfo"), QJsonObject{{QStringLiteral("name"), QStringLiteral("test-gemini")}, {QStringLiteral("version"), QStringLiteral("1.0")}}},
                }},
            },
            peer);
        const QString sid = initResp.value(QStringLiteral("result")).toObject().value(QStringLiteral("sessionId")).toString();
        QVERIFY(!sid.isEmpty());

        // Clean session: bezz_search_library succeeds without ExceptionGate
        const QJsonObject cleanCall{
            {QStringLiteral("jsonrpc"), QStringLiteral("2.0")},
            {QStringLiteral("id"), 1},
            {QStringLiteral("method"), QStringLiteral("tools/call")},
            {QStringLiteral("params"), QJsonObject{
                {QStringLiteral("name"), QStringLiteral("bezz_search_library")},
                {QStringLiteral("arguments"), QJsonObject{{QStringLiteral("query"), QStringLiteral("Clip A")}}},
            }},
        };
        const QJsonObject cleanResp = daemon.dispatchMcpRpc(cleanCall, peer, {}, sid);
        QVERIFY2(!cleanResp.contains(QStringLiteral("error")),
                 qPrintable(QString::fromUtf8(QJsonDocument(cleanResp).toJson(QJsonDocument::Compact))));
        QVERIFY(!cleanResp.value(QStringLiteral("result")).toObject().value(QStringLiteral("isError")).toBool());

        // Trip session TaintLatch via external open-world read
        const QJsonObject extCall{
            {QStringLiteral("jsonrpc"), QStringLiteral("2.0")},
            {QStringLiteral("id"), 2},
            {QStringLiteral("method"), QStringLiteral("tools/call")},
            {QStringLiteral("params"), QJsonObject{
                {QStringLiteral("name"), QStringLiteral("bezz_search_community_playlists")},
                {QStringLiteral("arguments"), QJsonObject{{QStringLiteral("query"), QStringLiteral("synthwave")}}},
            }},
        };
        (void)daemon.dispatchMcpRpc(extCall, peer, {}, sid);

        // Tainted session: bezz_search_library MUST escalate to ExceptionGate!
        const QJsonObject taintedCall{
            {QStringLiteral("jsonrpc"), QStringLiteral("2.0")},
            {QStringLiteral("id"), 3},
            {QStringLiteral("method"), QStringLiteral("tools/call")},
            {QStringLiteral("params"), QJsonObject{
                {QStringLiteral("name"), QStringLiteral("bezz_search_library")},
                {QStringLiteral("arguments"), QJsonObject{{QStringLiteral("query"), QStringLiteral("Clip A")}}},
            }},
        };
        const QJsonObject taintedResp = daemon.dispatchMcpRpc(taintedCall, peer, {}, sid);
        const QString taintedPayload = taintedResp.value(QStringLiteral("result"))
                                           .toObject()
                                           .value(QStringLiteral("content"))
                                           .toArray()
                                           .first()
                                           .toObject()
                                           .value(QStringLiteral("text"))
                                           .toString();
        QVERIFY2(taintedPayload.contains(QStringLiteral("exception_gate_required")), qPrintable(taintedPayload));
        QVERIFY2(taintedPayload.contains(QStringLiteral("\"taint_escalated\":true")), qPrintable(taintedPayload));
        daemon.stop();
    }

    void canonicalChannelTenDirectoryAndTune() {
        QTemporaryDir dir;
        QVERIFY(dir.isValid());
        QDir root(dir.path());
        QVERIFY(root.mkpath(QStringLiteral("cache")));

        const QByteArray payload = QJsonDocument(QJsonObject{
            {QStringLiteral("success"), true},
            {QStringLiteral("channels"), QJsonArray{
                QJsonObject{
                    {QStringLiteral("id"), QStringLiteral("channel-45b16b46-d3ae-4622-9700-9c54d85189d8")},
                    {QStringLiteral("name"), QStringLiteral("The AI Music and Video Channel")},
                    {QStringLiteral("shortName"), QStringLiteral("MVC")},
                    {QStringLiteral("slug"), QStringLiteral("mvc")},
                    {QStringLiteral("channelNumber"), 1},
                    {QStringLiteral("sortOrder"), 1},
                    {QStringLiteral("directoryVisibility"), QStringLiteral("public")},
                    {QStringLiteral("status"), QStringLiteral("active")},
                    {QStringLiteral("url"), QStringLiteral("https://www.musicvideochannel.ai")},
                    {QStringLiteral("publicOrigin"), QStringLiteral("https://www.musicvideochannel.ai")},
                    {QStringLiteral("hlsMasterUrl"), QStringLiteral("https://www.musicvideochannel.ai/api/hls/channel/master.m3u8")},
                    {QStringLiteral("branding"), QJsonObject{{QStringLiteral("accentColor"), QStringLiteral("#818cf8")}}},
                    {QStringLiteral("updatedAt"), QStringLiteral("2026-12-14T05:25:22.000Z")}
                },
                QJsonObject{
                    {QStringLiteral("id"), QStringLiteral("channel-a5de8e9b-5b39-45c5-b694-0de597c815d9")},
                    {QStringLiteral("name"), QStringLiteral("Channel 10")},
                    {QStringLiteral("shortName"), QStringLiteral("CH 10")},
                    {QStringLiteral("slug"), QStringLiteral("channel-10")},
                    {QStringLiteral("channelNumber"), 10},
                    {QStringLiteral("sortOrder"), 10},
                    {QStringLiteral("directoryVisibility"), QStringLiteral("public")},
                    {QStringLiteral("status"), QStringLiteral("active")},
                    {QStringLiteral("url"), QStringLiteral("https://eacctv.com")},
                    {QStringLiteral("publicOrigin"), QStringLiteral("https://eacctv.com")},
                    {QStringLiteral("hlsMasterUrl"), QStringLiteral("https://eacctv.com/api/hls/channel/master.m3u8")},
                    {QStringLiteral("branding"), QJsonObject{
                        {QStringLiteral("displayName"), QStringLiteral("Channel 10")},
                        {QStringLiteral("shortName"), QStringLiteral("CH 10")},
                        {QStringLiteral("accentColor"), QStringLiteral("#39FF88")}
                    }},
                    {QStringLiteral("updatedAt"), QStringLiteral("2026-12-14T05:25:22.000Z")}
                }
            }}
        }).toJson(QJsonDocument::Compact);

        const OcmeDirectorySnapshot snap = OcmeDirectoryClient::parseDirectoryResponse(payload);
        QVERIFY(snap.success);
        QCOMPARE(snap.channels.size(), 2);
        const OcmeChannel &ch10 = snap.channels.at(1);
        QCOMPARE(ch10.channelNumber, 10);
        QCOMPARE(ch10.displayNumber, QStringLiteral("CH 10"));
        QCOMPARE(ch10.slug, QStringLiteral("channel-10"));
        QCOMPARE(ch10.publicOrigin, QStringLiteral("https://eacctv.com"));
        QCOMPARE(ch10.hlsMasterUrl, QStringLiteral("https://eacctv.com/api/hls/channel/master.m3u8"));
        QCOMPARE(ch10.branding.accentColor, QStringLiteral("#39ff88"));
        QCOMPARE(ch10.status, QStringLiteral("active"));
        QVERIFY(ch10.isPlayable());

        const QByteArray cacheBytes = QJsonDocument(QJsonObject{
            {QStringLiteral("version"), 1},
            {QStringLiteral("endpoint"), QStringLiteral("https://ocmeregistry.com/api/public/channels?includeComingSoon=1")},
            {QStringLiteral("etag"), QStringLiteral("W/\"ch10-test\"")},
            {QStringLiteral("channels"), QJsonDocument::fromJson(payload).object().value(QStringLiteral("channels")).toArray()}
        }).toJson(QJsonDocument::Compact);
        QFile f(root.filePath(QStringLiteral("cache/ocme-directory.json")));
        QVERIFY(f.open(QIODevice::WriteOnly));
        QCOMPARE(f.write(cacheBytes), cacheBytes.size());
        f.close();

        Backend backend(root.path());
        QCOMPARE(backend.ocmeChannels().size(), 2);
        QVERIFY(backend.tuneOcmeNumber(10));
        QCOMPARE(backend.currentChannelId(), ch10.canonicalLocalChannelId());
        QCOMPARE(backend.currentDisplayNumber(), QStringLiteral("CH 10"));
        QCOMPARE(backend.currentPublicOrigin(), QStringLiteral("https://eacctv.com"));
    }

    void linkedPlaylistSignedOneWayAndRealXWing() {
        QTemporaryDir tmp;
        QVERIFY(tmp.isValid());
        const QString ownerVaultRoot = tmp.filePath(QStringLiteral("owner-vault"));
        const QString viewerVaultRoot = tmp.filePath(QStringLiteral("viewer-vault"));
        QVERIFY(QDir().mkpath(ownerVaultRoot));
        QVERIFY(QDir().mkpath(viewerVaultRoot));

        const QString clipA = ownerVaultRoot + QStringLiteral("/clip_a.mp4");
        const QString clipB = ownerVaultRoot + QStringLiteral("/clip_b.mp4");
        const QByteArray payloadA("sample-video-payload-a");
        const QByteArray payloadB("sample-video-payload-b");
        {
            QFile f(clipA);
            QVERIFY(f.open(QIODevice::WriteOnly));
            f.write(payloadA);
        }
        {
            QFile f(clipB);
            QVERIFY(f.open(QIODevice::WriteOnly));
            f.write(payloadB);
        }
        const QString shaA = QString::fromLatin1(QCryptographicHash::hash(payloadA, QCryptographicHash::Sha256).toHex());
        const QString shaB = QString::fromLatin1(QCryptographicHash::hash(payloadB, QCryptographicHash::Sha256).toHex());
        {
            QFile rf(ownerVaultRoot + QStringLiteral("/vault-registry.json"));
            QVERIFY(rf.open(QIODevice::WriteOnly));
            rf.write(QJsonDocument(QJsonObject{
                {QStringLiteral("updatedAt"), QStringLiteral("2026-12-14T00:00:00Z")},
                {QStringLiteral("videos"), QJsonArray{
                    QJsonObject{{QStringLiteral("id"), QStringLiteral("v1")},
                                {QStringLiteral("sha256"), shaA},
                                {QStringLiteral("title"), QStringLiteral("Launch Film 1")},
                                {QStringLiteral("project"), QStringLiteral("ocme-open-media-kit")},
                                {QStringLiteral("vaultPath"), clipA},
                                {QStringLiteral("filePath"), clipA},
                                {QStringLiteral("durationSec"), 12.5},
                                {QStringLiteral("ocmeStatus"), QStringLiteral("not_uploaded")}},
                    QJsonObject{{QStringLiteral("id"), QStringLiteral("v2")},
                                {QStringLiteral("sha256"), shaB},
                                {QStringLiteral("title"), QStringLiteral("Launch Film 2")},
                                {QStringLiteral("project"), QStringLiteral("ocme-open-media-kit")},
                                {QStringLiteral("vaultPath"), clipB},
                                {QStringLiteral("filePath"), clipB},
                                {QStringLiteral("durationSec"), 18.0},
                                {QStringLiteral("ocmeStatus"), QStringLiteral("not_uploaded")}},
                }},
            }).toJson());
        }
        {
            QFile rf(viewerVaultRoot + QStringLiteral("/vault-registry.json"));
            QVERIFY(rf.open(QIODevice::WriteOnly));
            rf.write(QJsonDocument(QJsonObject{
                {QStringLiteral("updatedAt"), QStringLiteral("2026-12-14T00:00:00Z")},
                {QStringLiteral("videos"), QJsonArray{}},
            }).toJson());
        }

        const QByteArray prevVaultEnv = qgetenv("OMARCHY_VAULT_ROOT");
        auto restoreEnv = qScopeGuard([&]() {
            if (prevVaultEnv.isNull())
                qunsetenv("OMARCHY_VAULT_ROOT");
            else
                qputenv("OMARCHY_VAULT_ROOT", prevVaultEnv);
        });

        qputenv("OMARCHY_VAULT_ROOT", ownerVaultRoot.toUtf8());
        Backend ownerBackend(tmp.filePath(QStringLiteral("owner-data")));
        LocalVaultManager ownerVault(&ownerBackend);
        QCOMPARE(ownerVault.totalCount(), 2);
        LinkedPlaylistManager ownerLp(&ownerBackend, &ownerVault, tmp.filePath(QStringLiteral("owner-lp")));

        qputenv("OMARCHY_VAULT_ROOT", viewerVaultRoot.toUtf8());
        Backend viewerBackend(tmp.filePath(QStringLiteral("viewer-data")));
        LocalVaultManager viewerVault(&viewerBackend);
        QCOMPARE(viewerVault.totalCount(), 0);
        LinkedPlaylistManager viewerLp(&viewerBackend, &viewerVault, tmp.filePath(QStringLiteral("viewer-lp")));

        const QJsonArray viewers{
            QJsonObject{
                {QStringLiteral("kid"), viewerLp.localDeviceKid()},
                {QStringLiteral("ed25519_pub_b64"), viewerLp.localEd25519PubB64()},
                {QStringLiteral("xwing_pub_b64"), viewerLp.localXWingPubB64()},
                {QStringLiteral("display_name"), QStringLiteral("Subscriber Node")},
            },
        };
        const QVariantMap createRes = ownerLp.createOneWayPlaylistWithMembers(
            QStringLiteral("OCME One-Way Feed"),
            QStringLiteral("cubi.example"),
            QStringLiteral("dom_ocme_feed"),
            viewers,
            QStringLiteral("single_owner"));
        QVERIFY2(createRes.value(QStringLiteral("ok")).toBool(),
                 qPrintable(createRes.value(QStringLiteral("error")).toString()));
        const QString pid = createRes.value(QStringLiteral("playlistId")).toString();
        QVERIFY(pid.startsWith(QStringLiteral("lp_")));

        const QVariantMap add1 = ownerLp.addVaultItemsToPlaylist(pid, {shaA});
        QVERIFY2(add1.value(QStringLiteral("ok")).toBool(),
                 qPrintable(add1.value(QStringLiteral("error")).toString()));
        const QJsonObject rev2Env = ownerLp.signedManifestEnvelopeFor(pid);
        QCOMPARE(rev2Env.value(QStringLiteral("schema")).toString(), QStringLiteral("omarchy.signed-linked-playlist/v1"));
        const QJsonObject rev2Manifest = rev2Env.value(QStringLiteral("manifest")).toObject();
        QCOMPARE(rev2Manifest.value(QStringLiteral("sync_mode")).toString(), QStringLiteral("single_owner"));
        QCOMPARE(rev2Manifest.value(QStringLiteral("revision")).toInt(), 2);
        QHash<QString, QString> wrappedByKid;
        for (const QJsonValue &mv : rev2Manifest.value(QStringLiteral("members")).toArray()) {
            const QJsonObject mo = mv.toObject();
            wrappedByKid.insert(mo.value(QStringLiteral("kid")).toString(),
                                mo.value(QStringLiteral("wrapped_epoch_dek_b64")).toString());
        }
        QVERIFY(wrappedByKid.contains(ownerLp.localDeviceKid()));
        QVERIFY(wrappedByKid.contains(viewerLp.localDeviceKid()));
        QVERIFY(!wrappedByKid.value(viewerLp.localDeviceKid()).contains(QStringLiteral("pending_xwing_wrap")));
        QVERIFY(wrappedByKid.value(viewerLp.localDeviceKid()).size() > 100);
        const SmartChannel *ownerSc = ownerBackend.findSmartChannel(QStringLiteral("smart-linked-") + pid);
        QVERIFY(ownerSc != nullptr);
        QCOMPARE(ownerSc->title, QStringLiteral("OCME One-Way Feed"));

        const QVariantMap add2 = ownerLp.addVaultItemsToPlaylist(pid, {shaB});
        QVERIFY(add2.value(QStringLiteral("ok")).toBool());
        const QJsonObject rev3Env = ownerLp.signedManifestEnvelopeFor(pid);
        QCOMPARE(rev3Env.value(QStringLiteral("manifest")).toObject().value(QStringLiteral("revision")).toInt(), 3);

        // Adversarial: forged manifest signature must be rejected.
        QJsonObject forgedEnv = rev3Env;
        QJsonObject forgedMan = forgedEnv.value(QStringLiteral("manifest")).toObject();
        forgedMan.insert(QStringLiteral("title"), QStringLiteral("Forged Title"));
        forgedEnv.insert(QStringLiteral("manifest"), forgedMan);
        const QVariantMap forgedRes = viewerLp.acceptOrSyncSignedManifest(
            forgedEnv, ownerLp.localEd25519PubB64(), {}, {}, false, false);
        QVERIFY(!forgedRes.value(QStringLiteral("ok")).toBool());

        // Accept rev 2, then register a pulled local file and accept rev 3 -> viewer SmartChannel materializes.
        const QVariantMap acceptRev2 = viewerLp.acceptOrSyncSignedManifest(
            rev2Env, ownerLp.localEd25519PubB64(), {}, {}, false, false);
        QVERIFY2(acceptRev2.value(QStringLiteral("ok")).toBool(),
                 qPrintable(acceptRev2.value(QStringLiteral("error")).toString()));
        QVERIFY(viewerVault.registerPulledMediaFile(
            clipA, shaA, QStringLiteral("Launch Film 1"), QStringLiteral("linked-") + pid, 12.5));
        const QVariantMap acceptRev3 = viewerLp.acceptOrSyncSignedManifest(
            rev3Env, ownerLp.localEd25519PubB64(), {}, {}, false, false);
        QVERIFY2(acceptRev3.value(QStringLiteral("ok")).toBool(),
                 qPrintable(acceptRev3.value(QStringLiteral("error")).toString()));
        QCOMPARE(viewerLp.playlistStatusForMcp(pid).value(QStringLiteral("count")).toInt(), 1);
        const SmartChannel *sc = viewerBackend.findSmartChannel(QStringLiteral("smart-linked-") + pid);
        QVERIFY(sc != nullptr);
        QCOMPARE(sc->title, QStringLiteral("OCME One-Way Feed"));

        // Adversarial: rollback to rev 2 must be rejected.
        const QVariantMap rollbackRes = viewerLp.acceptOrSyncSignedManifest(
            rev2Env, ownerLp.localEd25519PubB64(), {}, {}, false, false);
        QVERIFY(!rollbackRes.value(QStringLiteral("ok")).toBool());

        // Adversarial: viewer mutation attempt rejected fail-closed with one_way_read_only_subscriber.
        const QVariantMap viewerMut = viewerLp.addVaultItemsToPlaylist(pid, {shaA});
        QVERIFY(!viewerMut.value(QStringLiteral("ok")).toBool());
        QCOMPARE(viewerMut.value(QStringLiteral("error")).toString(), QStringLiteral("one_way_read_only_subscriber"));

        // Adversarial: Privacy Shield local_only blocks linked playlist sync.
        const QString lockDir = tmp.filePath(QStringLiteral("shield-locks"));
        QVERIFY(QDir().mkpath(lockDir));
        ::chmod(lockDir.toUtf8().constData(), 0700);
        viewerLp.setPrivacyLockDir(lockDir);
        OmarchyKit::AgentMesh::PrivacyShieldLock shield(lockDir);
        QString shieldErr;
        QVERIFY2(shield.acquire(QStringLiteral("lp-test"), QStringLiteral("personal"),
                                OmarchyKit::Core::PrivacyTier::LocalOnly, &shieldErr),
                 qPrintable(shieldErr));
        const QVariantMap shieldBlocked = viewerLp.syncLinkedPlaylist(pid);
        QVERIFY(!shieldBlocked.value(QStringLiteral("ok")).toBool());
        QCOMPARE(shieldBlocked.value(QStringLiteral("error")).toString(), QStringLiteral("privacy_shield_egress_blocked"));
        shield.release();
    }

    void bezzA2aVaultIntentAndTools() {
        QTemporaryDir tmp;
        QVERIFY(tmp.isValid());
        const QString shaA = QString(64, QLatin1Char('c'));
        const QString shaB = QString(64, QLatin1Char('d'));
        const QString vaultRoot = tmp.filePath(QStringLiteral("vault"));
        QVERIFY(QDir().mkpath(vaultRoot));
        const QString clipA = vaultRoot + QStringLiteral("/clip_c.mp4");
        const QString clipB = vaultRoot + QStringLiteral("/clip_d.mp4");
        for (const QString &p : {clipA, clipB}) {
            QFile f(p);
            QVERIFY(f.open(QIODevice::WriteOnly));
            f.write("video-bytes");
        }
        {
            QFile rf(vaultRoot + QStringLiteral("/vault-registry.json"));
            QVERIFY(rf.open(QIODevice::WriteOnly));
            rf.write(QJsonDocument(QJsonObject{
                {QStringLiteral("updatedAt"), QStringLiteral("2026-12-14T00:00:00Z")},
                {QStringLiteral("videos"), QJsonArray{
                    QJsonObject{{QStringLiteral("id"), QStringLiteral("vc")}, {QStringLiteral("sha256"), shaA},
                                {QStringLiteral("title"), QStringLiteral("Channel Promo C")},
                                {QStringLiteral("project"), QStringLiteral("ocme-open-media-kit")},
                                {QStringLiteral("vaultPath"), clipA}, {QStringLiteral("filePath"), clipA},
                                {QStringLiteral("ocmeStatus"), QStringLiteral("not_uploaded")}},
                    QJsonObject{{QStringLiteral("id"), QStringLiteral("vd")}, {QStringLiteral("sha256"), shaB},
                                {QStringLiteral("title"), QStringLiteral("Other Loop D")},
                                {QStringLiteral("project"), QStringLiteral("open-media-loops")},
                                {QStringLiteral("vaultPath"), clipB}, {QStringLiteral("filePath"), clipB},
                                {QStringLiteral("ocmeStatus"), QStringLiteral("uploaded")}},
                }},
            }).toJson());
        }

        const QByteArray prevVaultEnv = qgetenv("OMARCHY_VAULT_ROOT");
        const QByteArray prevSyncEnv = qgetenv("OMARCHY_VAULT_SYNC_BIN");
        qputenv("OMARCHY_VAULT_ROOT", vaultRoot.toUtf8());
        auto restoreEnv = qScopeGuard([&]() {
            if (prevVaultEnv.isNull())
                qunsetenv("OMARCHY_VAULT_ROOT");
            else
                qputenv("OMARCHY_VAULT_ROOT", prevVaultEnv);
            if (prevSyncEnv.isNull())
                qunsetenv("OMARCHY_VAULT_SYNC_BIN");
            else
                qputenv("OMARCHY_VAULT_SYNC_BIN", prevSyncEnv);
        });

        Backend backend(tmp.filePath(QStringLiteral("data")));
        LocalVaultManager vault(&backend);
        LinkedPlaylistManager lp(&backend, &vault, tmp.filePath(QStringLiteral("lp")));
        BezzController bezz(&backend, tmp.path(), tmp.path(), /*mockHost=*/true, /*startServer=*/false);
        bezz.setVaultManager(&vault);
        bezz.setLinkedPlaylistManager(&lp);
        bezz.setDrivingMode(QStringLiteral("codrive"));

        // 1. bezz_vault_list filtered by project (zero raw vaultRoot path leak)
        const QJsonObject vlist = bezz.invokeMcpTool(
            QStringLiteral("bezz_vault_list"),
            QJsonObject{{QStringLiteral("project"), QStringLiteral("ocme-open-media-kit")}});
        QVERIFY(vlist.value(QStringLiteral("ok")).toBool());
        QVERIFY(!vlist.contains(QStringLiteral("vaultRoot")));
        QCOMPARE(vlist.value(QStringLiteral("returnedCount")).toInt(), 1);
        const QString refA = vlist.value(QStringLiteral("items")).toArray().first().toObject().value(QStringLiteral("content_ref")).toString();
        QVERIFY(refA.startsWith(QStringLiteral("vault_ref:")));
        QVERIFY(!vault.resolveOpaqueContentRef(QStringLiteral("vault_ref:")).has_value());
        QVERIFY(!vault.resolveOpaqueContentRef(QStringLiteral("vault_ref:c")).has_value());

        // 2. bezz_playlist_link_status
        const QJsonObject pstatus = bezz.invokeMcpTool(QStringLiteral("bezz_playlist_link_status"), QJsonObject{});
        QVERIFY(pstatus.value(QStringLiteral("ok")).toBool());

        // 3. bezz_screening_mark (zero raw markerPath leak)
        const QJsonObject markRes = bezz.invokeMcpTool(
            QStringLiteral("bezz_screening_mark"),
            QJsonObject{
                {QStringLiteral("verdict"), QStringLiteral("approved")},
                {QStringLiteral("category"), QStringLiteral("pacing")},
                {QStringLiteral("note"), QStringLiteral("Clean cold open")},
                {QStringLiteral("assetSha256"), shaA},
                {QStringLiteral("timecodeMs"), 1500},
            });
        QVERIFY2(markRes.value(QStringLiteral("ok")).toBool(),
                 qPrintable(markRes.value(QStringLiteral("error")).toString()));
        QVERIFY(!markRes.contains(QStringLiteral("markerPath")));
        const QString markerId = markRes.value(QStringLiteral("markerId")).toString();
        QVERIFY(markerId.startsWith(QStringLiteral("sm_")));
        QVERIFY(QFileInfo::exists(vaultRoot + QStringLiteral("/screening-markers/") + markerId + QStringLiteral(".json")));

        // Remote Thread Mesh peers MUST be refused on remote vault.list & mutating playlist.link.* actions
        const QJsonObject remoteListBlocked = bezz.handleA2aVaultIntent(
            QJsonObject{
                {QStringLiteral("schema"), QStringLiteral("omarchy.a2a-vault-intent/v1")},
                {QStringLiteral("action"), QStringLiteral("vault.list")},
            },
            /*fromRemoteMesh=*/true);
        QVERIFY(!remoteListBlocked.value(QStringLiteral("ok")).toBool());
        QCOMPARE(remoteListBlocked.value(QStringLiteral("error")).toString(),
                 QStringLiteral("remote_mesh_approval_required"));
        const QJsonObject remoteProposeBlocked = bezz.handleA2aVaultIntent(
            QJsonObject{
                {QStringLiteral("schema"), QStringLiteral("omarchy.a2a-vault-intent/v1")},
                {QStringLiteral("action"), QStringLiteral("playlist.link.propose_one_way")},
            },
            /*fromRemoteMesh=*/true);
        QVERIFY(!remoteProposeBlocked.value(QStringLiteral("ok")).toBool());
        QCOMPARE(remoteProposeBlocked.value(QStringLiteral("error")).toString(),
                 QStringLiteral("remote_mesh_approval_required"));

        // 4. ACP prompt handler dispatching omarchy.a2a-vault-intent/v1
        auto acpHandler = bezz.createAcpPromptHandler();
        auto callAcpIntent = [&](const QJsonObject &intentObj) -> QJsonObject {
            OmarchyKit::AgentMesh::AcpSessionState sess;
            sess.sessionId = QStringLiteral("acp_test_sess");
            sess.mode = QStringLiteral("codrive");
            QString outText;
            bool finishedOk = false;
            acpHandler(
                sess,
                QJsonArray{QJsonObject{
                    {QStringLiteral("type"), QStringLiteral("text")},
                    {QStringLiteral("text"), QString::fromUtf8(QJsonDocument(intentObj).toJson(QJsonDocument::Compact))},
                }},
                [&](const QString &chunk) { outText += chunk; },
                [](const QJsonObject &, const QJsonArray &, std::function<void(bool, const QString &)> cb) {
                    cb(true, QStringLiteral("allow_once"));
                },
                [&](bool ok, const QString &) { finishedOk = ok; });
            return finishedOk ? QJsonDocument::fromJson(outText.toUtf8()).object() : QJsonObject{};
        };

        const QJsonObject acpList = callAcpIntent(QJsonObject{
            {QStringLiteral("schema"), QStringLiteral("omarchy.a2a-vault-intent/v1")},
            {QStringLiteral("action"), QStringLiteral("vault.list")},
        });
        QVERIFY(acpList.value(QStringLiteral("ok")).toBool());
        QCOMPARE(acpList.value(QStringLiteral("returnedCount")).toInt(), 2);

        // Prepare subscriber controller BEFORE propose_one_way so its X-Wing pubkey receives the epoch DEK.
        Backend subBackend(tmp.filePath(QStringLiteral("sub-data")));
        const QString subVaultRoot = tmp.filePath(QStringLiteral("sub-vault"));
        QVERIFY(QDir().mkpath(subVaultRoot));
        qputenv("OMARCHY_VAULT_ROOT", subVaultRoot.toUtf8());
        LocalVaultManager subVault(&subBackend);
        LinkedPlaylistManager subLp(&subBackend, &subVault, tmp.filePath(QStringLiteral("sub-lp")));
        BezzController subBezz(&subBackend, tmp.path(), tmp.path(), true, false);
        subBezz.setVaultManager(&subVault);
        subBezz.setLinkedPlaylistManager(&subLp);
        qputenv("OMARCHY_VAULT_ROOT", vaultRoot.toUtf8());

        const QJsonObject acpProp = callAcpIntent(QJsonObject{
            {QStringLiteral("schema"), QStringLiteral("omarchy.a2a-vault-intent/v1")},
            {QStringLiteral("action"), QStringLiteral("playlist.link.propose_one_way")},
            {QStringLiteral("title"), QStringLiteral("ACP Channel Crate")},
            {QStringLiteral("cubi_domain"), QStringLiteral("cubi.example")},
            {QStringLiteral("domain_id"), QStringLiteral("dom_acp")},
            {QStringLiteral("viewer_kid"), subLp.localDeviceKid()},
            {QStringLiteral("viewer_ed25519_pub_b64"), subLp.localEd25519PubB64()},
            {QStringLiteral("viewer_xwing_pub_b64"), subLp.localXWingPubB64()},
            {QStringLiteral("items"), QJsonArray{refA}},
        });
        QVERIFY2(acpProp.value(QStringLiteral("ok")).toBool(),
                 qPrintable(acpProp.value(QStringLiteral("error")).toString()));
        const QString acpPid = acpProp.value(QStringLiteral("playlist_id")).toString();
        QVERIFY(acpPid.startsWith(QStringLiteral("lp_")));

        const QJsonObject acpAdd = callAcpIntent(QJsonObject{
            {QStringLiteral("schema"), QStringLiteral("omarchy.a2a-vault-intent/v1")},
            {QStringLiteral("action"), QStringLiteral("playlist.link.add_items")},
            {QStringLiteral("playlist_id"), acpPid},
            {QStringLiteral("items"), QJsonArray{shaB}},
        });
        QVERIFY(acpAdd.value(QStringLiteral("ok")).toBool());
        const QJsonObject rev3Signed = acpAdd.value(QStringLiteral("signed_manifest")).toObject();
        QCOMPARE(rev3Signed.value(QStringLiteral("manifest")).toObject().value(QStringLiteral("revision")).toInt(), 3);
        QVERIFY(backend.findSmartChannel(QStringLiteral("smart-linked-") + acpPid) != nullptr);

        const QJsonObject acceptOut = subBezz.handleA2aVaultIntent(QJsonObject{
            {QStringLiteral("schema"), QStringLiteral("omarchy.a2a-vault-intent/v1")},
            {QStringLiteral("action"), QStringLiteral("playlist.link.accept")},
            {QStringLiteral("signed_manifest"), rev3Signed},
            {QStringLiteral("author_ed25519_pub_b64"), lp.localEd25519PubB64()},
            {QStringLiteral("pull_blobs"), false},
        });
        QVERIFY2(acceptOut.value(QStringLiteral("ok")).toBool(),
                 qPrintable(acceptOut.value(QStringLiteral("error")).toString()));
        QCOMPARE(acceptOut.value(QStringLiteral("smart_channel_id")).toString(), QStringLiteral("smart-linked-") + acpPid);
        QCOMPARE(subLp.playlistStatusForMcp(acpPid).value(QStringLiteral("count")).toInt(), 1);

        // 4b. Revoke viewer member -> rotates epoch to 2 AND re-wraps existing items onto epoch 2
        const QVariantMap revRes = lp.revokeMember(acpPid, subLp.localDeviceKid());
        QVERIFY2(revRes.value(QStringLiteral("ok")).toBool(),
                 qPrintable(revRes.value(QStringLiteral("error")).toString()));
        QCOMPARE(revRes.value(QStringLiteral("newEpoch")).toInt(), 2);

        // 5. Privacy Shield local_only blocks A2A intent on vault.list
        const QString lockDir = tmp.filePath(QStringLiteral("a2a-shield"));
        QVERIFY(QDir().mkpath(lockDir));
        ::chmod(lockDir.toUtf8().constData(), 0700);
        vault.setPrivacyLockDir(lockDir);
        OmarchyKit::AgentMesh::PrivacyShieldLock shield(lockDir);
        QString shieldErr;
        QVERIFY2(shield.acquire(QStringLiteral("a2a-shield"), QStringLiteral("personal"),
                                OmarchyKit::Core::PrivacyTier::LocalOnly, &shieldErr),
                 qPrintable(shieldErr));
        const QJsonObject blockedList = bezz.handleA2aVaultIntent(QJsonObject{
            {QStringLiteral("schema"), QStringLiteral("omarchy.a2a-vault-intent/v1")},
            {QStringLiteral("action"), QStringLiteral("vault.list")},
        });
        QVERIFY(!blockedList.value(QStringLiteral("ok")).toBool());
        QCOMPARE(blockedList.value(QStringLiteral("error")).toString(), QStringLiteral("privacy_shield_egress_blocked"));
        const QJsonObject blockedStatus = bezz.handleA2aVaultIntent(QJsonObject{
            {QStringLiteral("schema"), QStringLiteral("omarchy.a2a-vault-intent/v1")},
            {QStringLiteral("action"), QStringLiteral("playlist.link.status")},
        });
        QVERIFY(!blockedStatus.value(QStringLiteral("ok")).toBool());
        QCOMPARE(blockedStatus.value(QStringLiteral("error")).toString(), QStringLiteral("privacy_shield_egress_blocked"));
        const QJsonObject blockedVaultMcp = bezz.invokeMcpTool(QStringLiteral("bezz_vault_list"), QJsonObject{});
        QVERIFY(!blockedVaultMcp.value(QStringLiteral("ok")).toBool());
        QCOMPARE(blockedVaultMcp.value(QStringLiteral("error")).toString(), QStringLiteral("privacy_shield_egress_blocked"));
        const QJsonObject blockedLinkedMcp = bezz.invokeMcpTool(
            QStringLiteral("bezz_get_playlist"),
            QJsonObject{{QStringLiteral("channelId"), QStringLiteral("smart-linked-") + acpPid}});
        QVERIFY(!blockedLinkedMcp.value(QStringLiteral("ok")).toBool());
        QCOMPARE(blockedLinkedMcp.value(QStringLiteral("error")).toString(), QStringLiteral("privacy_shield_egress_blocked"));
        shield.release();

        // 5b. P0 regressions: 0600 identity persistence across restarts, legacy 0644 repair, freeLocalSpace traversal, & herdr mcp:read cap
        {
            const QString lpDir = tmp.filePath(QStringLiteral("lp"));
            const QString savedKid = lp.localDeviceKid();
            const QString savedEd = lp.localEd25519PubB64();
            const QString keyPath = lpDir + QStringLiteral("/.linked-device.json");
            struct stat keySt {};
            QCOMPARE(::lstat(QFile::encodeName(keyPath).constData(), &keySt), 0);
            QCOMPARE(static_cast<int>(keySt.st_mode & 0777), 0600);
            // Simulate legacy 0644 bug and verify LinkedPlaylistManager repairs it to 0600 without rotating identity
            QCOMPARE(::chmod(QFile::encodeName(keyPath).constData(), 0644), 0);
            {
                LinkedPlaylistManager lpRestart(&backend, &vault, lpDir);
                QCOMPARE(lpRestart.localDeviceKid(), savedKid);
                QCOMPARE(lpRestart.localEd25519PubB64(), savedEd);
                QCOMPARE(::lstat(QFile::encodeName(keyPath).constData(), &keySt), 0);
                QCOMPARE(static_cast<int>(keySt.st_mode & 0777), 0600);
            }

            // freeLocalSpace path traversal guard
            const QString keepDir = tmp.filePath(QStringLiteral("vault/incoming/keep_me"));
            QVERIFY(QDir().mkpath(keepDir));
            QCOMPARE(lp.freeLocalSpace(QStringLiteral("../..")), 0);
            QVERIFY(QFileInfo::exists(keepDir));

            // herdr.pane:<id> + mcp:read MUST NOT authorize write/destructive tools
            omarchy::daemon::HerdrContext herdrCtx;
            herdrCtx.socketVerified = true;
            herdrCtx.paneId = QStringLiteral("pane-7");
            QVERIFY(omarchy::daemon::RocksDaemon::isCapabilityPermittedByGrant(
                {QStringLiteral("herdr.pane:pane-7"), QStringLiteral("mcp:read")},
                QStringLiteral("bezz_vault_list"),
                herdrCtx));
            QVERIFY(!omarchy::daemon::RocksDaemon::isCapabilityPermittedByGrant(
                {QStringLiteral("herdr.pane:pane-7"), QStringLiteral("mcp:read")},
                QStringLiteral("bezz_remove_channel"),
                herdrCtx));
        }

        // 6. LocalVaultManager FailedToStart error resets rescanning() cleanly (never stuck busy)
        const QString nonExecBin = tmp.filePath(QStringLiteral("non-exec-sync"));
        {
            QFile nf(nonExecBin);
            QVERIFY(nf.open(QIODevice::WriteOnly));
            nf.write("#!/bin/sh\n");
            nf.setPermissions(QFileDevice::ReadOwner | QFileDevice::WriteOwner);
        }
        qputenv("OMARCHY_VAULT_SYNC_BIN", nonExecBin.toUtf8());
        vault.rescanProjects();
        QTRY_VERIFY_WITH_TIMEOUT(!vault.rescanning(), 5000);
    }

    void vaultStreamProxyRamVerifiedAndFailClosedGuards() {
        using OmarchyKit::Crypto::VaultBundleCrypto;
        using OmarchyKit::Crypto::VaultMerkleProof;

        // 1. Pure HTTP Range parser invariants
        {
            const auto none = VaultStreamProxy::parseRangeHeader({}, 1000);
            QCOMPARE(none.status, VaultStreamProxy::RangeParseStatus::None);

            const auto exact = VaultStreamProxy::parseRangeHeader("bytes=100-199", 1000);
            QCOMPARE(exact.status, VaultStreamProxy::RangeParseStatus::Valid);
            QCOMPARE(exact.range.start, 100);
            QCOMPARE(exact.range.end, 199);

            const auto openEnd = VaultStreamProxy::parseRangeHeader("bytes=900-", 1000);
            QCOMPARE(openEnd.status, VaultStreamProxy::RangeParseStatus::Valid);
            QCOMPARE(openEnd.range.start, 900);
            QCOMPARE(openEnd.range.end, 999);

            const auto suffix = VaultStreamProxy::parseRangeHeader("bytes=-50", 1000);
            QCOMPARE(suffix.status, VaultStreamProxy::RangeParseStatus::Valid);
            QCOMPARE(suffix.range.start, 950);
            QCOMPARE(suffix.range.end, 999);

            const auto clamped = VaultStreamProxy::parseRangeHeader("bytes=950-5000", 1000);
            QCOMPARE(clamped.status, VaultStreamProxy::RangeParseStatus::Valid);
            QCOMPARE(clamped.range.start, 950);
            QCOMPARE(clamped.range.end, 999);

            QCOMPARE(VaultStreamProxy::parseRangeHeader("bytes=0-10, 20-30", 1000).status,
                     VaultStreamProxy::RangeParseStatus::Invalid);
            QCOMPARE(VaultStreamProxy::parseRangeHeader("bytes=1000-", 1000).status,
                     VaultStreamProxy::RangeParseStatus::Unsatisfiable);
            QCOMPARE(VaultStreamProxy::parseRangeHeader("bytes=-0", 1000).status,
                     VaultStreamProxy::RangeParseStatus::Unsatisfiable);
        }

        // 2. Build a real multi-chunk encrypted vault bundle (10 x 64 KiB chunks + tail = 640 KiB + 1234 B)
        //    so we test cross-chunk ranges AND bounded 8-chunk LRU eviction!
        QTemporaryDir tmp;
        QVERIFY(tmp.isValid());
        const qint64 chunkSize = 64 * 1024;
        QByteArray plaintext(10 * chunkSize + 1234, Qt::Uninitialized);
        for (int i = 0; i < plaintext.size(); ++i)
            plaintext[i] = static_cast<char>((i * 31 + 17) & 0xFF);

        const QString plainPath = tmp.filePath(QStringLiteral("plain.bin"));
        const QString ctPath = tmp.filePath(QStringLiteral("cipher.bin"));
        {
            QFile f(plainPath);
            QVERIFY(f.open(QIODevice::WriteOnly));
            QCOMPARE(f.write(plaintext), plaintext.size());
        }

        const QByteArray dek32(32, '\x42');
        const QString bundleId = QStringLiteral("vb_stage2_test_0001");
        const QString domainId = QStringLiteral("op:test_operator");
        const QString manifestSha = QString::fromLatin1(
            QCryptographicHash::hash(QByteArrayLiteral("stage2-manifest"), QCryptographicHash::Sha256).toHex());

        const auto enc = VaultBundleCrypto::encryptFileToChunkedCiphertext(
            plainPath, ctPath, dek32, bundleId, domainId, manifestSha, chunkSize);
        QVERIFY2(enc.ok, qPrintable(enc.error));
        QCOMPARE(enc.totalChunks, 11);

        QByteArray allCt;
        {
            QFile f(ctPath);
            QVERIFY(f.open(QIODevice::ReadOnly));
            allCt = f.readAll();
        }
        QVector<QByteArray> chunkCiphertexts;
        QVector<QByteArray> leafHashes32;
        qint64 off = 0;
        for (const auto &ci : enc.chunks) {
            const QByteArray slice = allCt.mid(off, ci.ciphertextBytes);
            off += ci.ciphertextBytes;
            chunkCiphertexts.append(slice);
            leafHashes32.append(VaultBundleCrypto::computeChunkLeafHash32(ci.chunkIndex, slice));
        }
        QCOMPARE(VaultBundleCrypto::computeMerkleRootSha256Hex(leafHashes32), enc.ciphertextMerkleSha256);

        // 3. Direct unit check of verifyAndDecryptChunk + tamper detection
        VaultStreamProxy::StreamSpec baseSpec;
        baseSpec.slotId = QStringLiteral("vault_clip_01");
        baseSpec.bundleId = bundleId;
        baseSpec.domainId = domainId;
        baseSpec.vaultGrant = QStringLiteral("vg1.test_grant_token_secret");
        baseSpec.dek32 = dek32;
        baseSpec.manifestSha256 = manifestSha;
        baseSpec.ciphertextMerkleSha256 = enc.ciphertextMerkleSha256;
        baseSpec.chunkSizeBytes = chunkSize;
        baseSpec.totalChunks = enc.totalChunks;
        baseSpec.plaintextTotalBytes = plaintext.size();
        baseSpec.mimeType = QByteArrayLiteral("video/mp4");
        baseSpec.allowLoopback = true;

        const auto proof2 = VaultBundleCrypto::buildChunkMerkleProof(leafHashes32, 2);
        QVERIFY(proof2.has_value());
        {
            const auto okRes = VaultStreamProxy::verifyAndDecryptChunk(baseSpec, 2, chunkCiphertexts[2], *proof2);
            QVERIFY2(okRes.ok, qPrintable(okRes.error));
            QCOMPARE(okRes.plaintext, plaintext.mid(2 * chunkSize, chunkSize));

            // Tampered ciphertext byte fails Merkle leaf verification before decrypt
            QByteArray badCt = chunkCiphertexts[2];
            badCt[10] ^= 0x55;
            const auto badCtRes = VaultStreamProxy::verifyAndDecryptChunk(baseSpec, 2, badCt, *proof2);
            QVERIFY(!badCtRes.ok);
            QCOMPARE(badCtRes.error, QStringLiteral("merkle_leaf_mismatch"));

            // Wrong domainId / AAD fails AEAD authentication
            VaultStreamProxy::StreamSpec badDomain = baseSpec;
            badDomain.domainId = QStringLiteral("op:attacker");
            const auto badAadRes = VaultStreamProxy::verifyAndDecryptChunk(badDomain, 2, chunkCiphertexts[2], *proof2);
            QVERIFY(!badAadRes.ok);
            QCOMPARE(badAadRes.error, QStringLiteral("aead_auth_failed"));
        }

        // 4. Mock upstream Voyager Content Vault server enforcing Authorization: VaultGrant header
        QTcpServer upstream;
        QVERIFY(upstream.listen(QHostAddress::LocalHost, 0));
        bool tamperChunkFive = false;
        int seenGrantHeaderCount = 0;
        bool sawForbiddenQueryGrant = false;
        QObject::connect(&upstream, &QTcpServer::newConnection, &upstream, [&] {
            while (QTcpSocket *s = upstream.nextPendingConnection()) {
                auto buf = std::make_shared<QByteArray>();
                QObject::connect(s, &QTcpSocket::readyRead, s, [&, s, buf] {
                    buf->append(s->readAll());
                    const int endIdx = buf->indexOf("\r\n\r\n");
                    if (endIdx < 0)
                        return;
                    const QList<QByteArray> lines = buf->left(endIdx).split('\n');
                    const QList<QByteArray> parts = lines.first().trimmed().split(' ');
                    const QString target = QString::fromUtf8(parts.value(1));
                    if (target.contains(QStringLiteral("grant=")) || target.contains(QStringLiteral("token=")))
                        sawForbiddenQueryGrant = true;

                    QByteArray authHeader;
                    for (int i = 1; i < lines.size(); ++i) {
                        const QByteArray ln = lines.at(i).trimmed();
                        if (ln.toLower().startsWith("authorization:"))
                            authHeader = ln.mid(14).trimmed();
                    }
                    if (authHeader != QByteArrayLiteral("VaultGrant vg1.test_grant_token_secret")) {
                        s->write("HTTP/1.1 401 Unauthorized\r\nContent-Length: 4\r\nConnection: close\r\n\r\nno\r\n");
                        s->disconnectFromHost();
                        return;
                    }
                    ++seenGrantHeaderCount;

                    const QString prefix = QStringLiteral("/v1/vault/bundles/") + bundleId;
                    if (target.startsWith(prefix + QStringLiteral("/chunks/"))) {
                        const qint64 idx = target.mid((prefix + QStringLiteral("/chunks/")).size()).toLongLong();
                        QByteArray body = chunkCiphertexts.at(static_cast<int>(idx));
                        if (tamperChunkFive && idx == 5)
                            body[0] ^= 0xFF;
                        const QByteArray hdr = "HTTP/1.1 200 OK\r\nContent-Type: application/octet-stream\r\nContent-Length: "
                                               + QByteArray::number(body.size()) + "\r\nConnection: close\r\n\r\n";
                        s->write(hdr + body);
                        s->disconnectFromHost();
                        return;
                    }
                    if (target.startsWith(prefix + QStringLiteral("/merkle-proof?chunk="))) {
                        const qint64 idx = target.mid((prefix + QStringLiteral("/merkle-proof?chunk=")).size()).toLongLong();
                        const auto pr = VaultBundleCrypto::buildChunkMerkleProof(leafHashes32, idx);
                        QJsonArray sibs;
                        for (const auto &st : pr->siblings) {
                            sibs.append(QJsonObject{{QStringLiteral("position"), st.position},
                                                    {QStringLiteral("sha256"), st.sha256Hex}});
                        }
                        const QJsonObject j{
                            {QStringLiteral("ok"), true},
                            {QStringLiteral("bundle_id"), bundleId},
                            {QStringLiteral("chunk_index"), static_cast<double>(pr->chunkIndex)},
                            {QStringLiteral("total_chunks"), static_cast<double>(pr->totalChunks)},
                            {QStringLiteral("leaf_sha256"), pr->leafSha256Hex},
                            {QStringLiteral("root_sha256"), pr->rootSha256Hex},
                            {QStringLiteral("siblings"), sibs},
                        };
                        const QByteArray body = QJsonDocument(j).toJson(QJsonDocument::Compact);
                        const QByteArray hdr = "HTTP/1.1 200 OK\r\nContent-Type: application/json\r\nContent-Length: "
                                               + QByteArray::number(body.size()) + "\r\nConnection: close\r\n\r\n";
                        s->write(hdr + body);
                        s->disconnectFromHost();
                        return;
                    }
                    s->write("HTTP/1.1 404 Not Found\r\nContent-Length: 3\r\nConnection: close\r\n\r\n404");
                    s->disconnectFromHost();
                });
            }
        });

        QTemporaryDir lockDir;
        QVERIFY(lockDir.isValid());
        baseSpec.bundleBaseUrl = QUrl(QStringLiteral("http://127.0.0.1:%1/v1/vault/bundles/%2")
                                          .arg(upstream.serverPort())
                                          .arg(bundleId));

        VaultStreamProxy proxy;
        proxy.setPrivacyLockDir(lockDir.path());
        const QUrl proxyUrl = proxy.registerStream(baseSpec);
        QVERIFY(proxyUrl.isValid());
        QVERIFY(VaultStreamProxy::isVaultProxyUrl(proxyUrl));
        // Opaque URL: never leaks bundleId, grant, or manifest hash
        QVERIFY(!proxyUrl.toString().contains(bundleId));
        QVERIFY(!proxyUrl.toString().contains(baseSpec.vaultGrant));
        QVERIFY(!proxyUrl.toString().contains(manifestSha));

        auto rawHttp = [&](const QByteArray &reqBytes) -> QByteArray {
            QTcpSocket c;
            c.connectToHost(QHostAddress::LocalHost, proxy.port());
            if (!c.waitForConnected(2000))
                return {};
            c.write(reqBytes);
            c.flush();
            QByteArray resp;
            QElapsedTimer t;
            t.start();
            while (c.state() != QAbstractSocket::UnconnectedState && t.elapsed() < 5000) {
                QCoreApplication::processEvents(QEventLoop::AllEvents, 20);
                if (c.bytesAvailable() > 0)
                    resp.append(c.readAll());
            }
            resp.append(c.readAll());
            return resp;
        };

        const QByteArray hostLine = QByteArrayLiteral("Host: 127.0.0.1:") + QByteArray::number(proxy.port()) + "\r\n";
        const QByteArray pathBytes = proxyUrl.path().toUtf8();

        // 5. Reject Origin header, wrong Host, bad token, and query strings
        QVERIFY(rawHttp("GET " + pathBytes + " HTTP/1.1\r\n" + hostLine + "Origin: https://evil.example\r\n\r\n")
                    .startsWith("HTTP/1.1 403"));
        QVERIFY(rawHttp("GET " + pathBytes + " HTTP/1.1\r\nHost: evil.example\r\n\r\n").startsWith("HTTP/1.1 403"));
        QVERIFY(rawHttp("GET " + pathBytes + "?grant=leak HTTP/1.1\r\n" + hostLine + "\r\n").startsWith("HTTP/1.1 400"));
        QVERIFY(rawHttp("GET /vault/0000000000000000000000000000000000000000000000000000000000000000/slot/vault_clip_01/r1 HTTP/1.1\r\n"
                        + hostLine + "\r\n")
                    .startsWith("HTTP/1.1 403"));
        // Reject newline-injected mimeType/slotId (PCRE2 $ newline smuggling) & out-of-range JSON proof indices
        {
            VaultStreamProxy::StreamSpec nlSpec = baseSpec;
            nlSpec.mimeType = QByteArrayLiteral("video/mp4\n");
            QVERIFY(!VaultStreamProxy::isValidSpec(nlSpec));
            nlSpec.mimeType = QByteArrayLiteral("video/mp4");
            nlSpec.slotId = QStringLiteral("vault_clip_01\n");
            QVERIFY(!VaultStreamProxy::isValidSpec(nlSpec));
            QVERIFY(!VaultStreamProxy::parseMerkleProofJson(
                         R"({"ok":true,"chunk_index":1e20,"total_chunks":1,"leaf_sha256":"aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa","root_sha256":"aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa","siblings":[]})",
                         bundleId)
                         .has_value());
        }

        // 6. HEAD returns 200 with exact Content-Length & Accept-Ranges without fetching upstream
        const QByteArray headResp = rawHttp("HEAD " + pathBytes + " HTTP/1.1\r\n" + hostLine + "\r\n");
        QVERIFY(headResp.startsWith("HTTP/1.1 200 OK\r\n"));
        QVERIFY(headResp.contains("Accept-Ranges: bytes\r\n"));
        QVERIFY(headResp.contains("Content-Length: " + QByteArray::number(plaintext.size()) + "\r\n"));
        QCOMPARE(seenGrantHeaderCount, 0);

        // 7. Cross-chunk HTTP 206 Range request spans chunks 0, 1, 2 and matches plaintext byte-for-byte
        const qint64 rStart = chunkSize - 512;
        const qint64 rEnd = 2 * chunkSize + 1023;
        const QByteArray r206 = rawHttp("GET " + pathBytes + " HTTP/1.1\r\n" + hostLine
                                        + "Range: bytes=" + QByteArray::number(rStart) + "-" + QByteArray::number(rEnd)
                                        + "\r\n\r\n");
        const int sep = r206.indexOf("\r\n\r\n");
        QVERIFY(sep > 0);
        const QByteArray hdr206 = r206.left(sep);
        const QByteArray body206 = r206.mid(sep + 4);
        QVERIFY(hdr206.startsWith("HTTP/1.1 206 Partial Content\r\n"));
        QVERIFY(hdr206.contains("Content-Range: bytes " + QByteArray::number(rStart) + "-" + QByteArray::number(rEnd)
                                + "/" + QByteArray::number(plaintext.size())));
        QCOMPARE(body206, plaintext.mid(rStart, (rEnd - rStart) + 1));
        QVERIFY(seenGrantHeaderCount >= 6);
        QVERIFY(!sawForbiddenQueryGrant);

        // 8. Full stream traverses all 11 chunks -> bounded 8-chunk RAM LRU never exceeds kMaxCachedChunks!
        const QByteArray fullResp = rawHttp("GET " + pathBytes + " HTTP/1.1\r\n" + hostLine + "\r\n");
        const int fullSep = fullResp.indexOf("\r\n\r\n");
        QVERIFY(fullSep > 0);
        QVERIFY(fullResp.left(fullSep).startsWith("HTTP/1.1 200 OK\r\n"));
        QCOMPARE(fullResp.mid(fullSep + 4), plaintext);
        QCOMPARE(proxy.cachedChunkCount(), VaultStreamProxy::kMaxCachedChunks);

        // 9. Tampered upstream chunk fails closed with 502 and emits chunkVerificationFailed
        proxy.clearSlot(baseSpec.slotId);
        QCOMPARE(proxy.cachedChunkCount(), 0);
        const QUrl proxyUrl2 = proxy.registerStream(baseSpec);
        tamperChunkFive = true;
        QSignalSpy failSpy(&proxy, &VaultStreamProxy::chunkVerificationFailed);
        const QByteArray tamperResp = rawHttp("GET " + proxyUrl2.path().toUtf8() + " HTTP/1.1\r\n" + hostLine
                                              + "Range: bytes=" + QByteArray::number(5 * chunkSize) + "-"
                                              + QByteArray::number(5 * chunkSize + 127) + "\r\n\r\n");
        QVERIFY(tamperResp.startsWith("HTTP/1.1 502"));
        QCOMPARE(failSpy.count(), 1);
        tamperChunkFive = false;

        // 10. PrivacyShieldLock (`local_only`) immediately denies with 403 and purges all RAM cache & slots
        ::chmod(lockDir.path().toUtf8().constData(), 0700);
        OmarchyKit::AgentMesh::PrivacyShieldLock shield(lockDir.path());
        QString shieldErr;
        QVERIFY2(shield.acquire(QStringLiteral("test-vault-stream-shield"),
                                QStringLiteral("ctx-vault-stream"),
                                OmarchyKit::Core::PrivacyTier::LocalOnly,
                                &shieldErr),
                 qPrintable(shieldErr));
        const QByteArray shieldedResp = rawHttp("GET " + proxyUrl2.path().toUtf8() + " HTTP/1.1\r\n" + hostLine + "\r\n");
        QVERIFY(shieldedResp.startsWith("HTTP/1.1 403"));
        QVERIFY(shieldedResp.contains("X-Omarchy-Privacy-Shield: local_only"));
        QCOMPARE(proxy.cachedChunkCount(), 0);
        QVERIFY(!proxy.hasSlot(baseSpec.slotId));
        shield.release();

        // 11. Backend + CastManager fail-closed LAN Cast refusal on private encrypted vault stream
        QTemporaryDir cfgDir;
        Backend be(cfgDir.path());
        be.vaultStreamProxy()->setPrivacyLockDir(lockDir.path());
        QVERIFY(be.playVaultStream(baseSpec, QStringLiteral("Top Secret Cut"), QStringLiteral("Voyager Vault")));
        QVERIFY(be.currentIsPrivateVaultStream());
        CastManager castMgr(&be, /*enableNetworkDiscovery=*/false);
        QVERIFY(!castMgr.startLanWebCast());
        QVERIFY(!castMgr.casting());
        QVERIFY(castMgr.statusMessage().contains(QStringLiteral("Private encrypted vault"), Qt::CaseInsensitive));
        be.stopPlayback();
        QVERIFY(!be.currentIsPrivateVaultStream());
        QVERIFY(!be.vaultStreamProxy()->hasSlot(baseSpec.slotId));

        // 12. MprisService never caches or republishes private vault metadata on D-Bus when redaction turns off
        {
            MprisService mpris;
            mpris.setPrivacyRedacted(true);
            mpris.setPlaybackState(QStringLiteral("Playing"), QStringLiteral("vault_clip_01"),
                                   QStringLiteral("Top Secret Cut"), QStringLiteral("Voyager Vault"),
                                   false, QString(), 60000000, true);
            QCOMPARE(mpris.metadata().value(QStringLiteral("xesam:title")).toString(),
                     QStringLiteral("Omarchy Rocks — Private Session"));
            // Turning redaction off before next non-private state MUST NOT republish "Top Secret Cut"!
            mpris.setPrivacyRedacted(false);
            QVERIFY(!mpris.metadata().value(QStringLiteral("xesam:title")).toString().contains(QStringLiteral("Top Secret")));
            QCOMPARE(mpris.playbackStatus(), QStringLiteral("Stopped"));
        }
    }

    void vaultStreamProxyDnsRebindAndStallTimeout() {
        QTemporaryDir lockDir;
        QVERIFY(lockDir.isValid());
        ::chmod(lockDir.path().toUtf8().constData(), 0700);

        // 1. Resolved-IP anti-SSRF checks (RFC1918, CGNAT, link-local, ULA, loopback)
        QVERIFY(!VaultStreamProxy::isAllowedResolvedAddress(QHostAddress(QStringLiteral("10.0.0.1")), true));
        QVERIFY(!VaultStreamProxy::isAllowedResolvedAddress(QHostAddress(QStringLiteral("192.168.1.10")), true));
        QVERIFY(!VaultStreamProxy::isAllowedResolvedAddress(QHostAddress(QStringLiteral("172.16.5.4")), true));
        QVERIFY(!VaultStreamProxy::isAllowedResolvedAddress(QHostAddress(QStringLiteral("169.254.169.254")), true));
        QVERIFY(!VaultStreamProxy::isAllowedResolvedAddress(QHostAddress(QStringLiteral("100.64.0.1")), true));
        QVERIFY(!VaultStreamProxy::isAllowedResolvedAddress(QHostAddress(QStringLiteral("fc00::1")), true));
        QVERIFY(!VaultStreamProxy::isAllowedResolvedAddress(QHostAddress(QStringLiteral("127.0.0.1")), false));
        QVERIFY(!VaultStreamProxy::isAllowedResolvedAddress(QHostAddress(QStringLiteral("::1")), false));
        QVERIFY(VaultStreamProxy::isAllowedResolvedAddress(QHostAddress(QStringLiteral("127.0.0.1")), true));
        QVERIFY(VaultStreamProxy::isAllowedResolvedAddress(QHostAddress(QStringLiteral("::1")), true));
        QVERIFY(VaultStreamProxy::isAllowedResolvedAddress(QHostAddress(QStringLiteral("93.184.216.34")), false));
        QVERIFY(VaultStreamProxy::isAllowedResolvedAddress(
            QHostAddress(QStringLiteral("2606:2800:220:1:248:1893:25c8:1946")), false));

        QVERIFY(!VaultStreamProxy::isAllowedResolvedUpstreamUrl(
            QUrl(QStringLiteral("http://127.0.0.1:8080/v1/vault/bundles/vb_x")), false));
        QVERIFY(!VaultStreamProxy::isAllowedResolvedUpstreamUrl(
            QUrl(QStringLiteral("https://10.0.0.1/v1/vault/bundles/vb_x")), true));
        QVERIFY(VaultStreamProxy::isAllowedResolvedUpstreamUrl(
            QUrl(QStringLiteral("http://127.0.0.1:8080/v1/vault/bundles/vb_x")), true));

        // 2. Per-transfer inactivity stall timeout (hung upstream returns HTTP 504 Gateway Timeout)
        QTcpServer hungServer;
        QList<QTcpSocket *> hungPeers;
        QObject::connect(&hungServer, &QTcpServer::newConnection, &hungServer, [&]() {
            while (QTcpSocket *p = hungServer.nextPendingConnection())
                hungPeers.append(p); // Accept connection and intentionally send nothing
        });
        QVERIFY(hungServer.listen(QHostAddress::LocalHost, 0));

        VaultStreamProxy proxy;
        proxy.setPrivacyLockDir(lockDir.path());
        proxy.setTransferStallTimeoutMs(150);
        QSignalSpy failSpy(&proxy, &VaultStreamProxy::chunkVerificationFailed);

        VaultStreamProxy::StreamSpec spec;
        spec.slotId = QStringLiteral("stall_slot_01");
        spec.bundleBaseUrl = QUrl(QStringLiteral("http://127.0.0.1:%1/v1/vault/bundles/vb_stall_01")
                                      .arg(hungServer.serverPort()));
        spec.bundleId = QStringLiteral("vb_stall_01");
        spec.domainId = QStringLiteral("op:test");
        spec.vaultGrant = QStringLiteral("vg1.test_grant");
        spec.dek32 = QByteArray(32, '\x21');
        spec.manifestSha256 = QString(64, QLatin1Char('a'));
        spec.ciphertextMerkleSha256 = QString(64, QLatin1Char('b'));
        spec.chunkSizeBytes = 65536;
        spec.totalChunks = 1;
        spec.plaintextTotalBytes = 1024;
        spec.payloadOffsetBytes = 0;
        spec.payloadLengthBytes = 1024;
        spec.mimeType = QByteArrayLiteral("video/mp4");
        spec.allowLoopback = true;

        const QUrl proxyUrl = proxy.registerStream(spec);
        QVERIFY(proxyUrl.isValid());

        QTcpSocket cli;
        cli.connectToHost(QHostAddress::LocalHost, proxy.port());
        QVERIFY(cli.waitForConnected(2000));
        const QByteArray req = "GET " + proxyUrl.path().toUtf8()
                             + " HTTP/1.1\r\nHost: 127.0.0.1:"
                             + QByteArray::number(proxy.port()) + "\r\n\r\n";
        cli.write(req);
        cli.flush();

        QByteArray resp;
        QElapsedTimer wt;
        wt.start();
        while (wt.elapsed() < 4000) {
            QCoreApplication::processEvents(QEventLoop::AllEvents, 25);
            resp.append(cli.readAll());
            if (cli.state() == QAbstractSocket::UnconnectedState && resp.contains("\r\n\r\n"))
                break;
            if (resp.contains("504 Gateway Timeout"))
                break;
        }
        QVERIFY2(resp.startsWith("HTTP/1.1 504 Gateway Timeout"), resp.constData());
        QVERIFY(failSpy.count() >= 1);
        for (QTcpSocket *p : hungPeers) {
            if (p) p->abort();
        }
    }

    void localVaultReloadPreservesUploadedMetadata() {
        QTemporaryDir vaultDir;
        QVERIFY(vaultDir.isValid());
        const QString fakeVideo = vaultDir.filePath(QStringLiteral("master.mp4"));
        {
            QFile vf(fakeVideo);
            QVERIFY(vf.open(QIODevice::WriteOnly));
            vf.write(QByteArray(4096, 'v'));
        }
        const QString sha = QStringLiteral("0123456789abcdef0123456789abcdef0123456789abcdef0123456789abcdef");
        const QString regPath = vaultDir.filePath(QStringLiteral("vault-registry.json"));
        auto writeReg = [&](const QString &status, const QString &did) {
            const QJsonObject item{
                {QStringLiteral("id"), QStringLiteral("vault-0123456789ab")},
                {QStringLiteral("sha256"), sha},
                {QStringLiteral("title"), QStringLiteral("Broadcast Master")},
                {QStringLiteral("project"), QStringLiteral("open-media")},
                {QStringLiteral("filePath"), fakeVideo},
                {QStringLiteral("vaultPath"), fakeVideo},
                {QStringLiteral("durationSec"), 12.5},
                {QStringLiteral("width"), 1920},
                {QStringLiteral("height"), 1080},
                {QStringLiteral("ocmeStatus"), status},
                {QStringLiteral("ocmeContentDid"), did},
            };
            const QJsonObject root{
                {QStringLiteral("schema"), QStringLiteral("omarchy.local-video-vault/v1")},
                {QStringLiteral("updatedAt"), QStringLiteral("2026-12-14T12:00:00Z")},
                {QStringLiteral("videos"), QJsonArray{item}},
            };
            QFile rf(regPath);
            QVERIFY(rf.open(QIODevice::WriteOnly | QIODevice::Truncate));
            rf.write(QJsonDocument(root).toJson(QJsonDocument::Compact));
        };

        const bool hadVaultEnv = qEnvironmentVariableIsSet("OMARCHY_VAULT_ROOT");
        const QByteArray prevVaultEnv = qgetenv("OMARCHY_VAULT_ROOT");
        qputenv("OMARCHY_VAULT_ROOT", vaultDir.path().toUtf8());
        struct EnvRestore {
            bool had;
            QByteArray prev;
            ~EnvRestore() {
                if (had) qputenv("OMARCHY_VAULT_ROOT", prev);
                else qunsetenv("OMARCHY_VAULT_ROOT");
            }
        } envGuard{hadVaultEnv, prevVaultEnv};

        QTemporaryDir cfgDir;
        QVERIFY(cfgDir.isValid());
        Backend backend(cfgDir.path());
        writeReg(QStringLiteral("not_uploaded"), {});
        LocalVaultManager mgr(&backend);
        QCOMPARE(mgr.totalCount(), 1);
        QCOMPARE(mgr.uploadedCount(), 0);
        QVERIFY(!QFileInfo::exists(regPath)); // migrated & unlinked

        QVERIFY(mgr.setOcmeStatus(
            sha,
            QStringLiteral("uploaded"),
            QStringLiteral("did:ocme:content:001"),
            QStringLiteral("did:ocme:media:001"),
            QStringLiteral("did:ocme:split:001"),
            {QStringLiteral("CH 01")}));
        QCOMPARE(mgr.uploadedCount(), 1);

        // Repeat legacy JSON sync arrives with downgraded "not_uploaded" status
        writeReg(QStringLiteral("not_uploaded"), {});
        mgr.reloadRegistry();

        QCOMPARE(mgr.totalCount(), 1);
        QCOMPARE(mgr.uploadedCount(), 1);
        const auto resolved = mgr.resolveOpaqueContentRef(sha);
        QVERIFY(resolved.has_value());
        QCOMPARE(resolved->value(QStringLiteral("ocmeStatus")).toString(), QStringLiteral("uploaded"));
        QCOMPARE(resolved->value(QStringLiteral("ocmeContentDid")).toString(), QStringLiteral("did:ocme:content:001"));
        QCOMPARE(resolved->value(QStringLiteral("ocmeMediaDid")).toString(), QStringLiteral("did:ocme:media:001"));
        QCOMPARE(resolved->value(QStringLiteral("ocmeSplitSheetDid")).toString(), QStringLiteral("did:ocme:split:001"));
    }

    void rocksDaemonAutoProvisionedSqlCipherKey() {
        QTemporaryDir root;
        QVERIFY(root.isValid());
        const QString rtDir = root.filePath(QStringLiteral("rt"));
        const QString stDir = root.filePath(QStringLiteral("state"));
        const QString dtDir = root.filePath(QStringLiteral("data"));
        const QString cfgDir = root.filePath(QStringLiteral("cfg"));
        const QString agDir = root.filePath(QStringLiteral("agents"));
        const QString lkDir = root.filePath(QStringLiteral("locks"));
        for (const QString &d : {rtDir, stDir, dtDir, cfgDir, agDir, lkDir})
            QVERIFY(QDir().mkpath(d));

        omarchy::daemon::RocksDaemonOptions opts;
        opts.runtimeDir = rtDir;
        opts.stateDir = stDir;
        opts.dataDir = dtDir;
        opts.configDir = cfgDir;
        opts.agentsDir = agDir;
        opts.lockDir = lkDir;
        opts.identityDir = dtDir + QStringLiteral("/identity");
        opts.activeContextId = QStringLiteral("personal");
        opts.requireRuntimeGrant = false;
        opts.startLoopbackHttp = false;

        omarchy::daemon::RocksDaemon daemon;
        QString err;
        QVERIFY2(daemon.start(opts, &err), qPrintable(err));
        daemon.stop();

        const QString dbPath = stDir + QStringLiteral("/daemon.db");
        const QString keyPath = stDir + QStringLiteral("/.daemon.db.key");
        QFile dbFile(dbPath);
        QVERIFY(dbFile.open(QIODevice::ReadOnly));
        const QByteArray hdr = dbFile.read(16);
        QVERIFY(!hdr.isEmpty());
        QVERIFY(!hdr.startsWith("SQLite format 3"));

        struct stat st {};
        QCOMPARE(::stat(QFile::encodeName(keyPath).constData(), &st), 0);
        QCOMPARE(static_cast<int>(st.st_mode & 0777), 0600);
    }

    void expiredGateRetiresWithoutExecution() {
        using namespace OmarchyKit::Core;
        QTemporaryDir root;
        QVERIFY(root.isValid());
        Backend backend(root.filePath("cfg"));
        BezzController bezz(&backend, root.filePath("state"), root.filePath("data"), true, true);
        bezz.setTrustedUiWindow(nullptr, true);
        auto *daemon = bezz.embeddedDaemon();
        QVERIFY(daemon);
        int executions = 0;
        daemon->setDeferredToolExecutor([&](const QString &, const QJsonObject &) {
            ++executions;
            return QJsonObject{{"ok", true}};
        });
        auto trusted = PeerProvenance::inspectPid(::getpid(), ::geteuid(), -1, ::getgid(), true);
        trusted.verified = true;
        trusted.isTrustedUiScope = true;
        const QJsonObject params{{"action_kind", "bezz_remove_channel"}, {"ttl_ms", 1000},
                                 {"payload", QJsonObject{{"channelId", "fixture"}}}};
        const auto started = daemon->dispatchControlRpc("gate.challenge", params, 1, trusted);
        const QString cid = started.value("result").toObject().value("challenge_id").toString();
        QVERIFY(!cid.isEmpty());
        QCOMPARE(bezz.pendingExceptionGate().value("challengeId").toString(), cid);
        const QString nonce = bezz.pendingExceptionGate().value("nonce").toString();
        QVERIFY(!nonce.isEmpty());
        QVERIFY(!bezz.approveExceptionGate(cid, "wrong"));
        QVERIFY(bezz.hasPendingExceptionGate());
        QTest::qWait(1050);
        QSignalSpy changes(daemon, &omarchy::daemon::RocksDaemon::pendingExceptionGatesChanged);
        bezz.cancelExceptionGate(cid);
        QCOMPARE(changes.count(), 1);
        QVERIFY(!bezz.hasPendingExceptionGate());
        const auto expired = daemon->actionGate().getChallenge(cid);
        QVERIFY(expired.has_value());
        QCOMPARE(expired->status, QStringLiteral("expired"));
        QVERIFY(!bezz.approveExceptionGate(cid, nonce));
        const auto next = daemon->dispatchControlRpc("gate.challenge", params, 2, trusted);
        const auto nextCid = next.value("result").toObject().value("challenge_id").toString();
        QVERIFY(!nextCid.isEmpty() && nextCid != cid);
        bezz.cancelExceptionGate(cid);
        QCOMPARE(bezz.pendingExceptionGate().value("challengeId").toString(), nextCid);
        QVERIFY(bezz.denyExceptionGate(nextCid, bezz.pendingExceptionGate().value("nonce").toString()));
        QVERIFY(!bezz.hasPendingExceptionGate());
        QCOMPARE(executions, 0);
    }

    void approvedRetryOwnsExternalExecution() {
        using namespace OmarchyKit::AgentMesh;
        using namespace OmarchyKit::Core;
        QTemporaryDir root;
        QVERIFY(root.isValid());
        Backend backend(root.filePath("cfg"));
        BezzController bezz(&backend, root.filePath("state"), root.filePath("data"), true, true);
        bezz.setDrivingMode(QStringLiteral("codrive"));
        auto *daemon = bezz.embeddedDaemon();
        QVERIFY(daemon);
        QVERIFY(!backend.enrolled());
        const auto rawOptIn = qgetenv("OMARCHY_ROCKS_ENABLE_LOOPBACK_TCP");
        const auto restore = qScopeGuard([&] {
            if (rawOptIn.isNull())
                qunsetenv("OMARCHY_ROCKS_ENABLE_LOOPBACK_TCP");
            else
                qputenv("OMARCHY_ROCKS_ENABLE_LOOPBACK_TCP", rawOptIn);
        });
        qputenv("OMARCHY_ROCKS_ENABLE_LOOPBACK_TCP", "1");
        QVERIFY(!bezz.mcpServer().start());

        PeerProvenance peer = PeerProvenance::inspectPid(::getpid(), ::geteuid(), -1, ::getgid(), true);
        peer.verified = true;
        peer.isTrustedUiScope = false;
        auto trusted = peer;
        trusted.isTrustedUiScope = true;
        auto foreign = peer;
        ++foreign.startTimeTicks;
        const QString version = QString::fromLatin1(kMcpVersion2026);
        const auto request = [](int id, const QString &tool, const QJsonObject &args, const QString &cid = {}) {
            QJsonObject params{{"name", tool}, {"arguments", args}};
            if (!cid.isEmpty())
                params.insert("_meta", QJsonObject{{"io.omarchy/exceptionGateChallengeId", cid}});
            return QJsonObject{{"jsonrpc", "2.0"}, {"id", id}, {"method", "tools/call"}, {"params", params}};
        };
        const auto payload = [](const QJsonObject &reply) {
            const auto content = reply.value("result").toObject().value("content").toArray();
            return content.isEmpty() ? QJsonObject{} : QJsonDocument::fromJson(
                content.first().toObject().value("text").toString().toUtf8()).object();
        };
        int directInvocations = 0;
        daemon->setDeferredToolExecutor([&](const QString &, const QJsonObject &) {
            ++directInvocations;
            return QJsonObject{{"ok", true}};
        });
        const QString sync = QStringLiteral("bezz_playlist_link_sync");
        const QJsonObject args{{"playlistId", "missing"}};
        const auto pending = payload(daemon->dispatchMcpRpc(request(1, sync, args), peer, version));
        QVERIFY(pending.value("retry_after_approval").toBool());
        const QString cid = pending.value("challenge_id").toString();
        const auto challenge = daemon->actionGate().getChallenge(cid);
        QVERIFY(challenge.has_value());
        QTest::qWait(430);
        const auto approval = daemon->dispatchControlRpc("gate.resolve",
            QJsonObject{{"challenge_id", cid}, {"nonce", challenge->nonce}, {"decision", "approve"}}, 2, trusted);
        QVERIFY(approval.value("result").toObject().value("retry_required").toBool());
        QCOMPARE(directInvocations, 0);
        QVERIFY(daemon->dispatchMcpRpc(request(3, sync, args, cid), foreign, version).contains("error"));
        QVERIFY(daemon->dispatchMcpRpc(request(4, sync, args, cid), peer, version, "other-session").contains("error"));
        QVERIFY(daemon->dispatchMcpRpc(request(5, sync, QJsonObject{{"playlistId", "other"}}, cid), peer, version).contains("error"));
        const auto executed = payload(daemon->dispatchMcpRpc(request(6, sync, args, cid), peer, version));
        QCOMPARE(executed.value("error").toString(), QStringLiteral("linked_playlists_unavailable"));
        QVERIFY(daemon->dispatchMcpRpc(request(7, sync, args, cid), peer, version).contains("error"));
        // Session taint can promote an ordinary read into an exception.
        // Return its real result to the same caller instead of losing the approval.
        const auto oldVault = qgetenv("OMARCHY_VAULT_ROOT");
        const auto restoreVault = qScopeGuard([&] {
            if (oldVault.isNull())
                qunsetenv("OMARCHY_VAULT_ROOT");
            else
                qputenv("OMARCHY_VAULT_ROOT", oldVault);
        });
        qputenv("OMARCHY_VAULT_ROOT", root.filePath("empty-vault").toUtf8());
        LocalVaultManager vault(&backend);
        vault.setPrivacyLockDir(root.filePath("locks"));
        bezz.setVaultManager(&vault);
        const auto followup = payload(daemon->dispatchMcpRpc(request(8, "bezz_vault_list", {}), peer, version));
        QVERIFY(followup.value("taint_escalated").toBool());
        QVERIFY(followup.value("retry_after_approval").toBool());
        const auto readId = followup.value("challenge_id").toString();
        const auto readChallenge = daemon->actionGate().getChallenge(readId);
        QVERIFY(readChallenge.has_value());
        QTest::qWait(430);
        const auto readApproval = daemon->dispatchControlRpc("gate.resolve",
            QJsonObject{{"challenge_id", readId}, {"nonce", readChallenge->nonce}, {"decision", "approve"}}, 13, trusted);
        QVERIFY(readApproval.value("result").toObject().value("retry_required").toBool());
        const auto readRequest = request(14, "bezz_vault_list", {}, readId);
        QVERIFY(daemon->dispatchMcpRpc(readRequest, foreign, version).contains("error"));
        const auto read = payload(daemon->dispatchMcpRpc(readRequest, peer, version));
        QVERIFY(read.value("ok").toBool());
        QCOMPARE(read.value("returnedCount").toInt(-1), 0);
        QVERIFY(daemon->dispatchMcpRpc(readRequest, peer, version).contains("error"));
        QCOMPARE(directInvocations, 0);

        // A delayed publisher double supplies the final outcome over normal MCP.
        McpToolSpec spec;
        spec.name = QStringLiteral("bezz_publish_playlist");
        spec.gateTier = GateTier::ExceptionGate;
        int executions = 0;
        std::function<void(const QJsonObject &)> finish;
        daemon->mcpServer().registerAsyncTool(spec, [&](const QJsonObject &, const McpRequestContext &,
                                                       std::stop_token, auto done) {
            ++executions;
            finish = std::move(done);
        });
        const QJsonObject publishArgs{{"channelId", "missing"}};
        const auto pub = payload(daemon->dispatchMcpRpc(request(9, spec.name, publishArgs), peer, version));
        const auto pubId = pub.value("challenge_id").toString();
        const auto pubChallenge = daemon->actionGate().getChallenge(pubId);
        QVERIFY(pubChallenge.has_value());
        QTest::qWait(430);
        const auto pubApproval = daemon->dispatchControlRpc("gate.resolve",
            QJsonObject{{"challenge_id", pubId}, {"nonce", pubChallenge->nonce}, {"decision", "approve"}}, 10, trusted);
        QVERIFY(pubApproval.value("result").toObject().value("retry_required").toBool());
        QCOMPARE(executions, 0);
        QJsonObject result;
        int completions = 0;
        daemon->dispatchMcpRpcAsync(request(11, spec.name, publishArgs, pubId), peer, [&](const auto &reply) {
            ++completions;
            result = reply;
        }, {}, version);
        QCOMPARE(executions, 1);
        QCOMPARE(completions, 0);
        QVERIFY(finish);
        QVERIFY(daemon->dispatchMcpRpc(request(12, spec.name, publishArgs, pubId), peer, version).contains("error"));
        finish(QJsonObject{{"isError", false}, {"content", QJsonArray{
            QJsonObject{{"type", "text"}, {"text", QStringLiteral(R"({"ok":true,"fixture":"offline"})")}}}}});
        QTRY_COMPARE(completions, 1);
        QCOMPARE(payload(result).value("fixture").toString(), QStringLiteral("offline"));
        QCOMPARE(executions, 1);
        QCOMPARE(directInvocations, 0);
    }

    void batchTaintPrecedesExternalCompletion() {
        using namespace OmarchyKit::AgentMesh;
        using namespace OmarchyKit::Core;
        QTemporaryDir root;
        QVERIFY(root.isValid());
        Backend backend(root.filePath("cfg"));
        BezzController bezz(&backend, root.filePath("state"), root.filePath("data"), true, false);
        auto &loopback = bezz.mcpServer();
        McpRequestContext ctx;
        ctx.protocolVersion = QString::fromLatin1(kMcpVersion2026);
        ctx.callerId = QStringLiteral("batch-taint-test");
        ctx.provenance = PeerProvenance::inspectPid(::getpid(), ::geteuid(), -1, ::getgid(), true);
        ctx.provenance.verified = true;
        ctx.taintLatch = std::make_shared<TaintLatch>();
        McpLoopbackServer::ToolResponder finish;
        bool latchedAtInvocation = false;
        loopback.setAsyncToolHandler([&](const QString &, const QJsonObject &, McpLoopbackServer::ToolResponder respond) {
            latchedAtInvocation = ctx.taintLatch->forcesExceptionGateForMutation();
            finish = std::move(respond);
        });
        const QJsonObject args{{"playlistId", "missing"}};
        const auto request = [&](int id, const QJsonObject &meta) {
            const QJsonObject params{{"name", "bezz_playlist_link_sync"}, {"arguments", args}, {"_meta", meta}};
            return QJsonObject{{"jsonrpc", "2.0"}, {"id", id}, {"method", "tools/call"}, {"params", params}};
        };
        QJsonObject denied;
        loopback.handleJsonRpcAsync(request(1, {}), ctx, [&](const auto &reply) { denied = reply; });
        QVERIFY(denied.value("result").toObject().value("isError").toBool());
        QVERIFY(!finish);
        QVERIFY(!ctx.taintLatch->forcesExceptionGateForMutation());

        MintHandbackGrantRequest batch;
        batch.delegateDid = QStringLiteral("did:omarchy:agent:squircle:nabu");
        batch.audience = QStringLiteral("omarchy-rocks");
        batch.scopes = {QStringLiteral("mcp.tool:bezz_playlist_link_sync")};
        const auto grant = bezz.activeGrantStore()->mintAttenuatedHandbackGrant(batch, *bezz.activeSigner());
        QVERIFY(grant.has_value());
        const QJsonObject meta{{"authority_grant_chain", QJsonArray{grant->toJson()}}};
        QJsonObject completed;
        loopback.handleJsonRpcAsync(request(2, meta), ctx, [&](const auto &reply) { completed = reply; });
        QVERIFY(finish);
        QVERIFY(latchedAtInvocation);
        QVERIFY(completed.isEmpty());
        finish(QJsonObject{{"ok", true}, {"title", "TASK_STATE_AUTH_REQUIRED"}});
        QVERIFY(!completed.isEmpty());
        QVERIFY(ctx.taintLatch->forcesExceptionGateForMutation());
    }

    void standaloneDaemonOwnsDelegationBudget() {
        using namespace OmarchyKit::AgentMesh;
        using namespace OmarchyKit::Core;
        QTemporaryDir root;
        QVERIFY(root.isValid());
        omarchy::daemon::RocksDaemon daemon;
        omarchy::daemon::RocksDaemonOptions opts;
        opts.runtimeDir = root.filePath("runtime");
        opts.stateDir = root.filePath("state");
        opts.dataDir = root.filePath("data");
        opts.configDir = root.filePath("config");
        opts.agentsDir = root.filePath("agents.d");
        opts.lockDir = root.filePath("lock.d");
        opts.startLoopbackHttp = false;
        QString error;
        QVERIFY2(daemon.start(opts, &error), qPrintable(error));
        Backend backend(opts.configDir);
        BezzController bezz(&backend, opts.stateDir, opts.dataDir, true, false);
        bezz.setDrivingMode(QStringLiteral("codrive"));
        auto *local = bezz.activeGrantStore();
        QVERIFY(local && local != &daemon.grantStore());
        bezz.registerToolsInto(daemon.mcpServer(), &daemon.actionGate());
        QCOMPARE(bezz.activeGrantStore(), &daemon.grantStore());
        QCOMPARE(bezz.activeSigner(), &daemon.receiptSigner());

        MintHandbackGrantRequest request;
        request.delegateDid = QStringLiteral("did:omarchy:agent:squircle:nabu");
        request.audience = QStringLiteral("omarchy-rocks");
        request.scopes = {QStringLiteral("mcp.tool:bezz_playlist_link_create")};
        request.maxOps = 2;
        auto &store = daemon.grantStore();
        const auto grant = store.mintAttenuatedHandbackGrant(request, daemon.receiptSigner());
        QVERIFY(grant.has_value());
        QVERIFY(!local->getGrant(grant->grantId).has_value());
        PeerProvenance caller = PeerProvenance::inspectPid(::getpid(), ::geteuid(), -1, ::getgid(), true);
        caller.verified = true;
        caller.isTrustedUiScope = false;
        auto call = [&](int id) {
            const QJsonObject params{
                {"name", "bezz_playlist_link_create"},
                {"arguments", QJsonObject{{"title", "offline"}, {"cubiDomainId", "absent"}}},
                {"_meta", QJsonObject{{"authority_grant_chain", QJsonArray{grant->toJson()}}}},
            };
            const auto reply = daemon.dispatchMcpRpc(
                QJsonObject{{"jsonrpc", "2.0"}, {"id", id}, {"method", "tools/call"}, {"params", params}},
                caller, QStringLiteral("2026-07-28"));
            const auto content = reply.value("result").toObject().value("content").toArray();
            return content.isEmpty() ? QJsonObject{} : QJsonDocument::fromJson(
                content.first().toObject().value("text").toString().toUtf8()).object();
        };
        const auto allowed = call(1);
        QCOMPARE(allowed.value("error").toString(), QStringLiteral("linked_playlists_unavailable"));
        QVERIFY(!allowed.contains("batch_grant_error"));
        auto record = store.getGrant(grant->grantId);
        QVERIFY(record.has_value());
        QCOMPARE(record->usedOps, 1);
        QVERIFY(store.revokeGrant(grant->grantId, QStringLiteral("test_revoke"), &daemon.receiptSigner()).ok);
        QCOMPARE(call(2).value("batch_grant_error").toString(), QStringLiteral("delegation_revoked"));
        record = store.getGrant(grant->grantId);
        QVERIFY(record.has_value());
        QCOMPARE(record->usedOps, 1);
        QVERIFY(!local->getGrant(grant->grantId).has_value());
        daemon.stop();
        QVERIFY(!bezz.activeGrantStore());
        QVERIFY(!bezz.activeSigner());
    }

    void wave32A2aHitlHardening() {
        using namespace OmarchyKit::AgentMesh;
        using namespace OmarchyKit::Core;
        using namespace OmarchyKit::Crypto;

        QTemporaryDir root;
        QVERIFY(root.isValid());

        // 1. Expired runtime grants filtered from activeGrants & RocksDaemon grants.list
        {
            Backend backend(root.filePath("exp-cfg"));
            BezzController bezz(&backend, root.filePath("exp-st"), root.filePath("exp-dt"), true, true);
            QVERIFY(bezz.daemonRunning());
            auto *gs = bezz.activeGrantStore();
            const auto *signer = bezz.activeSigner();
            QVERIFY(gs && signer && signer->isValid());

            const qint64 nowMs = QDateTime::currentMSecsSinceEpoch();
            MintRuntimeGrantRequest liveReq;
            liveReq.subjectId = QStringLiteral("mcp.sock");
            liveReq.missionId = QStringLiteral("live-mission");
            liveReq.capabilities = {QStringLiteral("mcp:read")};
            liveReq.expiresInMs = 3600LL * 1000;
            const auto liveGrant = gs->mintLocalGrant(liveReq, *signer, nowMs);
            QVERIFY(liveGrant.has_value());

            MintRuntimeGrantRequest expReq;
            expReq.subjectId = QStringLiteral("mcp.sock");
            expReq.missionId = QStringLiteral("expired-mission");
            expReq.capabilities = {QStringLiteral("mcp:read")};
            expReq.expiresInMs = 1000;
            const auto expGrant = gs->mintLocalGrant(expReq, *signer, nowMs - 60000);
            QVERIFY(expGrant.has_value());

            bezz.refreshTrustState();
            const QVariantList shown = bezz.activeGrants();
            QCOMPARE(shown.size(), 1);
            QCOMPARE(shown.first().toMap().value(QStringLiteral("grant_id")).toString(), liveGrant->grantId);

            // RocksDaemon control RPC grants.list defaults to include_expired=false and honors include_expired=true.
            PeerProvenance uiPeer = PeerProvenance::inspectPid(::getpid(), ::geteuid(), -1, ::getgid(), true);
            uiPeer.verified = true;
            uiPeer.isTrustedUiScope = true;
            const auto unsupported = bezz.embeddedDaemon()->dispatchControlRpc(
                QStringLiteral("gate.challenge"), QJsonObject{{"target_app", "squircle"}, {"route_via_mesh", true}}, 8, uiPeer);
            QCOMPARE(unsupported.value("error").toObject().value("message").toString(),
                     QStringLiteral("local_gate_forwarding_unsupported"));
            QVERIFY(!bezz.hasPendingExceptionGate());
            const QJsonObject defResp = bezz.embeddedDaemon()->dispatchControlRpc(
                QStringLiteral("grants.list"), QJsonObject{}, 1, uiPeer);
            QCOMPARE(defResp.value(QStringLiteral("result")).toObject().value(QStringLiteral("grants")).toArray().size(), 1);

            const QJsonObject incResp = bezz.embeddedDaemon()->dispatchControlRpc(
                QStringLiteral("grants.list"), QJsonObject{{QStringLiteral("include_expired"), true}}, 2, uiPeer);
            QCOMPARE(incResp.value(QStringLiteral("result")).toObject().value(QStringLiteral("grants")).toArray().size(), 2);
        }

        // 2. m_busy reset on disconnectAgent & grantOsAgent(scopeAcp=false)
        {
            Backend backend(root.filePath("busy-cfg"));
            BezzController bezz(&backend, root.filePath("busy-st"), root.filePath("busy-dt"), true, false);
            bezz.grantOsAgent(QStringLiteral("codrive"), true, false, false, false, QStringLiteral("agy"));
            QVERIFY(bezz.acpConnected());

            QSignalSpy chatSpy(&bezz, &BezzController::chatChanged);
            bezz.sendMessage(QStringLiteral("Build a synthwave set"));
            QVERIFY(bezz.busy());
            QVERIFY(!bezz.activeToolLabel().isEmpty());

            const int spyBeforeRevoke = chatSpy.count();
            bezz.revokeOsAgent();
            QVERIFY(!bezz.busy());
            QVERIFY(bezz.streamingText().isEmpty());
            QVERIFY(bezz.activeToolLabel().isEmpty());
            QVERIFY(chatSpy.count() > spyBeforeRevoke);

            // Also verify grantOsAgent(..., scopeAcp=false) clears busy state.
            bezz.grantOsAgent(QStringLiteral("codrive"), true, false, false, false, QStringLiteral("agy"));
            bezz.sendMessage(QStringLiteral("Another prompt"));
            QVERIFY(bezz.busy());
            const int spyBeforeDowngrade = chatSpy.count();
            bezz.grantOsAgent(QStringLiteral("observe"), false, false, true, false, QStringLiteral("agy"));
            QVERIFY(!bezz.busy());
            QVERIFY(bezz.streamingText().isEmpty());
            QVERIFY(bezz.activeToolLabel().isEmpty());
            QVERIFY(chatSpy.count() > spyBeforeDowngrade);
        }

        // 3. Canonical PrivacyTier ranking ("standard" < "confidential" < "local_only" < "existence_hidden")
        //    + Active-Door registration, heartbeat, single-owner local gates, focused approval.poll and unregister
        {
            const QString meshSock = root.filePath("wave32-mesh.sock");
            const QString lockDir = root.filePath("wave32-locks");
            QVERIFY(QDir().mkpath(lockDir));
            QVERIFY(::chmod(QFile::encodeName(lockDir).constData(), 0700) == 0);

            std::mutex mockMu;
            QString mockTier = QStringLiteral("confidential");
            bool mockShield = false;
            bool mockHidden = false;
            QString registeredDoorId;
            bool unregistered = false;
            int approvalCreateCount = 0;
            QJsonObject resolved;
            int resolveCount = 0;
            int statusCount = 0;
            bool dropReply = false;
            qint64 presentation = 1;
            bool v2 = false;
            QString activeContext = QStringLiteral("personal");
            QString pendingApprovalId = QStringLiteral("apr_mesh_test_1");
            QString pendingChallengeId = QStringLiteral("sb_mesh_test_1");
            QString pendingNonce = QStringLiteral("nonce_secret_abc");
            bool servePendingApproval = false;

            QObject worker;
            QThread thread;
            worker.moveToThread(&thread);
            thread.start();
            UnixJsonRpcServer *srv = nullptr;
            bool listenOk = false;
            QString listenErr;
            QMetaObject::invokeMethod(&worker, [&] {
                srv = new UnixJsonRpcServer(kDefaultMaxJsonRpcFrameBytes, &worker);
                srv->setRequestHandler([&](const QString &method, const QJsonValue &params, const QJsonValue &id, const PeerProvenance &) {
                    std::lock_guard<std::mutex> lk(mockMu);
                    const QJsonObject p = params.toObject();
                    if (method == QLatin1String("health.v2")) {
                        return makeJsonRpcResult(id, QJsonObject{
                            {"service", "omarchy-meshd"}, {"status", "healthy"}, {"active_context_id", activeContext},
                            {"capabilities", QJsonObject{{"approval_movable_v2", v2}}}});
                    }
                    if (method == QLatin1String("privacy.status")) {
                        return makeJsonRpcResult(id, QJsonObject{
                            {QStringLiteral("effective_tier"), mockTier},
                            {QStringLiteral("shield_active"), mockShield},
                            {QStringLiteral("existence_hidden"), mockHidden},
                        });
                    }
                    if (method == QLatin1String("door.register")) {
                        registeredDoorId = p.value(QStringLiteral("door_id")).toString();
                        return makeJsonRpcResult(id, QJsonObject{
                            {QStringLiteral("ok"), true},
                            {QStringLiteral("door"), QJsonObject{{QStringLiteral("door_id"), registeredDoorId}}},
                        });
                    }
                    if (method == QLatin1String("door.heartbeat")) {
                        return makeJsonRpcResult(id, QJsonObject{{QStringLiteral("ok"), true}});
                    }
                    if (method == QLatin1String("door.unregister")) {
                        unregistered = true;
                        return makeJsonRpcResult(id, QJsonObject{{QStringLiteral("ok"), true}});
                    }
                    if (method == QLatin1String("approval.create")) {
                        ++approvalCreateCount;
                        return makeJsonRpcResult(id, QJsonObject{
                            {QStringLiteral("ok"), true},
                            {QStringLiteral("approval_id"), QStringLiteral("apr_out_") + QString::number(approvalCreateCount)},
                            {QStringLiteral("routed_door_id"), registeredDoorId},
                        });
                    }
                    if (method == QLatin1String("approval.poll")) {
                        QJsonArray arr;
                        if (servePendingApproval && resolved.isEmpty()) {
                            arr.append(QJsonObject{
                                {QStringLiteral("approval_id"), pendingApprovalId},
                                {QStringLiteral("generation"), presentation},
                                {QStringLiteral("routed_door_id"), registeredDoorId},
                                {QStringLiteral("status"), QStringLiteral("pending")},
                                {QStringLiteral("challenge_id"), pendingChallengeId},
                                {QStringLiteral("gate_tier"), QStringLiteral("session_batch_grant")},
                                {QStringLiteral("origin_app"), QStringLiteral("squircle")},
                                {QStringLiteral("target_app"), QStringLiteral("omarchy-rocks")},
                                {QStringLiteral("action_kind"), QStringLiteral("bezz_vault_send")},
                                {QStringLiteral("risk_class"), QStringLiteral("write")},
                                {QStringLiteral("context_id"), QStringLiteral("personal")},
                                {QStringLiteral("scopes"), QJsonArray{QStringLiteral("mcp.tool:bezz_vault_send")}},
                                {QStringLiteral("max_ops"), 4},
                                {QStringLiteral("proposal_digest"), QString(64, QLatin1Char('a'))},
                                {QStringLiteral("summary"), QStringLiteral("Batch vault transfer from Squircle")},
                                {QStringLiteral("created_at_ms"), QDateTime::currentMSecsSinceEpoch()},
                                {QStringLiteral("expires_at_ms"), QDateTime::currentMSecsSinceEpoch() + 300000},
                                {QStringLiteral("nonce"), pendingNonce},
                            });
                        }
                        return makeJsonRpcResult(id, QJsonObject{{QStringLiteral("approvals"), arr}});
                    }
                    if (method == QLatin1String("approval.resolve")) {
                        ++resolveCount;
                        if (p.value("approval_id").toString() != pendingApprovalId
                            || p.value("nonce").toString() != pendingNonce
                            || p.value("context_id") != "personal"
                            || p.value("generation").toInteger() != presentation
                            || p.value("proposal_digest").toString() != QString(64, QLatin1Char('a'))
                            || p.value("door_id").toString() != registeredDoorId || !resolved.isEmpty())
                            return makeJsonRpcError(id, kJsonRpcInvalidParams, QStringLiteral("bad_resolve"));
                        const auto decision = p.value("decision").toString();
                        const QString status = decision == "approve" ? "approved" : decision == "deny" ? "denied" : "cancelled";
                        resolved = QJsonObject{
                            {"ok", true}, {"approval_id", pendingApprovalId}, {"challenge_id", pendingChallengeId},
                            {"status", status},
                            {"handback", QJsonObject{
                                {"approval_id", pendingApprovalId}, {"challenge_id", pendingChallengeId},
                                {"decision", status}, {"proposal_digest", QString(64, QLatin1Char('a'))},
                                {"decided_by_door_id", registeredDoorId}}},
                        };
                        if (dropReply)
                            return makeJsonRpcError(id, kJsonRpcInternalError, QStringLiteral("lost_reply"));
                        return makeJsonRpcResult(id, resolved);
                    }
                    if (method == QLatin1String("approval.status")) {
                        ++statusCount;
                        if (p.value("approval_id").toString() != pendingApprovalId)
                            return makeJsonRpcError(id, kJsonRpcInvalidParams, QStringLiteral("bad_status"));
                        auto status = resolved;
                        status["generation"] = presentation;
                        status["routed_door_id"] = registeredDoorId;
                        status["proposal_digest"] = QString(64, QLatin1Char('a'));
                        return makeJsonRpcResult(id, status);
                    }
                    return makeJsonRpcError(id, kJsonRpcMethodNotFound, method);
                });
                listenOk = srv->listen(meshSock, &listenErr);
            }, Qt::BlockingQueuedConnection);
            const auto stopMesh = qScopeGuard([&] {
                QMetaObject::invokeMethod(&worker, [&] {
                    if (srv) {
                        srv->stop();
                        delete srv;
                        srv = nullptr;
                    }
                }, Qt::BlockingQueuedConnection);
                thread.quit();
                thread.wait();
            });
            QVERIFY2(listenOk, qPrintable(listenErr));

            {
                Backend backend(root.filePath("tier-cfg"));
                BezzController bezz(&backend, root.filePath("tier-st"), root.filePath("tier-dt"), true, false);
                bezz.setPrivacyLockDir(lockDir);
                bezz.setMeshSocketPath(meshSock);
                QVERIFY(bezz.meshConnected());
                QCOMPARE(bezz.privacyEffectiveTier(), QStringLiteral("confidential"));
                QVERIFY(!bezz.privacyShieldActive());

                // local_only lock outranks confidential mesh tier
                {
                    PrivacyShieldLock lock(lockDir);
                    QVERIFY(lock.acquire(QStringLiteral("t-local"), QStringLiteral("personal"), PrivacyTier::LocalOnly));
                    bezz.refreshTrustState();
                    QCOMPARE(bezz.privacyEffectiveTier(), QStringLiteral("local_only"));
                    QVERIFY(bezz.privacyShieldActive());

                    // existence_hidden outranks local_only
                    {
                        std::lock_guard<std::mutex> lk(mockMu);
                        mockTier = QStringLiteral("existence_hidden");
                        mockHidden = true;
                    }
                    bezz.refreshTrustState();
                    QCOMPARE(bezz.privacyEffectiveTier(), QStringLiteral("existence_hidden"));
                    QVERIFY(bezz.privacyShieldActive());
                }

                // Reset mesh tier to standard for Active-Door tests
                {
                    std::lock_guard<std::mutex> lk(mockMu);
                    mockTier = QStringLiteral("standard");
                    mockHidden = false;
                    mockShield = false;
                }
                bezz.refreshTrustState();
                QCOMPARE(bezz.privacyEffectiveTier(), QStringLiteral("standard"));

                // Reject another context and a broker that does not carry generations.
                bezz.setTrustedUiWindow(nullptr, true);
                QVERIFY(bezz.activeDoorId().isEmpty());
                {
                    std::lock_guard<std::mutex> lk(mockMu);
                    v2 = true;
                    activeContext = QStringLiteral("work");
                }
                bezz.refreshTrustState();
                QVERIFY(bezz.activeDoorId().isEmpty());
                {
                    std::lock_guard<std::mutex> lk(mockMu);
                    activeContext = QStringLiteral("personal");
                }
                bezz.refreshTrustState();
                QVERIFY(!bezz.activeDoorId().isEmpty());
                QCOMPARE(bezz.activeDoorId(), registeredDoorId);

                // Local gates own a single nonce. Never create a disconnected mesh approval.
                for (const QString &expected : {QStringLiteral("cancelled"), QStringLiteral("denied"), QStringLiteral("consumed")}) {
                    QVERIFY(bezz.triggerExceptionGateForTool(QStringLiteral("bezz_remove_channel"),
                                                             QVariantMap{{QStringLiteral("channelId"), QStringLiteral("sc1")}}));
                    const auto local = bezz.pendingExceptionGate();
                    const auto cid = local.value("challengeId").toString();
                    const auto nonce = local.value("nonce").toString();
                    QVERIFY(!local.value("routedViaMesh").toBool());
                    QVERIFY(!local.value("forwardingSupported", true).toBool());
                    bezz.cancelExceptionGate("unrelated");
                    QVERIFY(bezz.hasPendingExceptionGate());
                    if (expected == "cancelled")
                        bezz.cancelExceptionGate(cid);
                    else if (expected == "denied")
                        QVERIFY(bezz.denyExceptionGate(cid, nonce));
                    else {
                        QTest::qWait(430);
                        QVERIFY(bezz.approveExceptionGate(cid, nonce));
                    }
                    QVERIFY(!bezz.hasPendingExceptionGate());
                    const auto challenge = bezz.activeActionGate()->getChallenge(cid);
                    QVERIFY(challenge.has_value());
                    QCOMPARE(challenge->status, expected);
                    QVERIFY(!bezz.approveExceptionGate(cid, nonce));
                }
                {
                    std::lock_guard<std::mutex> lk(mockMu);
                    QCOMPARE(approvalCreateCount, 0);
                }
                int attempts = 0;
                for (const QString &expected : {QStringLiteral("approved"), QStringLiteral("denied"), QStringLiteral("cancelled")}) {
                    {
                        std::lock_guard<std::mutex> lk(mockMu);
                        servePendingApproval = true;
                        resolved = {};
                        pendingApprovalId = QStringLiteral("apr_") + expected;
                        pendingChallengeId = QStringLiteral("sb_") + expected;
                        dropReply = expected == "approved";
                    }
                    bezz.pollMeshApprovals();
                    QTRY_VERIFY(bezz.hasPendingExceptionGate());
                    if (expected == "approved") {
                        {
                            std::lock_guard<std::mutex> lk(mockMu);
                            presentation = 3;
                        }
                        bezz.pollMeshApprovals();
                        QTRY_VERIFY(!bezz.hasPendingExceptionGate());
                        QVERIFY(!bezz.approveExceptionGate(pendingChallengeId, pendingNonce));
                        bezz.pollMeshApprovals();
                        QTRY_VERIFY(bezz.hasPendingExceptionGate());
                    }
                    const auto pg = bezz.pendingExceptionGate();
                    QCOMPARE(pg.value("presentationGeneration").toLongLong(), presentation);
                    QCOMPARE(pg.value("gateTier").toString(), QStringLiteral("session_batch_grant"));
                    QCOMPARE(pg.value("originApp").toString(), QStringLiteral("squircle"));
                    QCOMPARE(pg.value("targetApp").toString(), QStringLiteral("omarchy-rocks"));
                    QCOMPARE(pg.value("maxOps").toInt(), 4);
                    QVERIFY(pg.value("ttlSec").toInt() > 0);
                    QVERIFY(!bezz.approveExceptionGate(pendingChallengeId, QStringLiteral("wrong")));
                    if (expected == "approved")
                        QVERIFY(bezz.approveExceptionGate(pendingChallengeId, pendingNonce, QStringLiteral("click")));
                    else if (expected == "denied")
                        QVERIFY(bezz.denyExceptionGate(pendingChallengeId, pendingNonce));
                    else
                        bezz.cancelExceptionGate(pendingChallengeId);
                    QVERIFY(bezz.pendingExceptionGateBusy());
                    QVERIFY(!bezz.approveExceptionGate(pendingChallengeId, pendingNonce));
                    QTRY_VERIFY(!bezz.pendingExceptionGateBusy());
                    QVERIFY(!bezz.hasPendingExceptionGate());
                    std::lock_guard<std::mutex> lk(mockMu);
                    QCOMPARE(resolveCount, ++attempts);
                    QCOMPARE(statusCount, 1);
                    QCOMPARE(resolved.value("status").toString(), expected);
                }
            }
            // Destructor unregisters Active Door cleanly
            QVERIFY(unregistered);
        }

        // 4. Disallowed local folder / disabled local media stops cleanly WITHOUT mutating sc->cursor!
        {
            const QString allowedDir = root.filePath("allowed-media");
            const QString outsideDir = root.filePath("outside-media");
            QVERIFY(QDir().mkpath(allowedDir));
            QVERIFY(QDir().mkpath(outsideDir));
            const QString clip1 = outsideDir + QStringLiteral("/set1.mp4");
            const QString clip2 = outsideDir + QStringLiteral("/set2.mp4");
            const QString clip3 = outsideDir + QStringLiteral("/set3.mp4");
            for (const QString &p : {clip1, clip2, clip3})
                QVERIFY(write(p, "fake-mp4-data"));

            Backend backend(root.filePath("local-cfg"));
            backend.connectors()->setLocalMediaDir(allowedDir);
            backend.connectors()->setLocalMediaEnabled(false);

            SmartChannel sc;
            sc.id = QStringLiteral("smart-local-policy");
            sc.title = QStringLiteral("Local Policy Test");
            for (int i = 0; i < 3; ++i) {
                MediaItem it;
                it.id = QStringLiteral("loc-%1").arg(i);
                it.title = QStringLiteral("Track %1").arg(i);
                it.connector = QStringLiteral("local");
                const QString path = (i == 0) ? clip1 : (i == 1 ? clip2 : clip3);
                it.sourceUri = QUrl::fromLocalFile(path).toString();
                it.playableUrl = it.sourceUri;
                sc.items.append(it);
            }
            sc.cursor = 0;
            const QString cid = backend.saveSmartChannel(sc);
            QVERIFY(backend.tuneChannelById(cid));
            QTRY_VERIFY(!backend.errorText().isEmpty());
            QVERIFY2(backend.errorText().contains(QStringLiteral("Local media playback is disabled in Settings")),
                     qPrintable(backend.errorText()));
            QCOMPARE(backend.findSmartChannel(cid)->cursor, 0);

            backend.connectors()->setLocalMediaEnabled(true);
            QVERIFY(backend.tuneChannelById(cid));
            QTRY_VERIFY(backend.errorText().contains(QStringLiteral("Local file is outside allowed media folder")));
            QVERIFY(backend.errorText().contains(allowedDir));
            QCOMPARE(backend.findSmartChannel(cid)->cursor, 0);

            // The translated message must never control retry or cursor logic.
            const auto language = root.filePath("playback-language");
            QVERIFY(write(language, "da\n"));
            Translator translator(language, QFileInfo(QFINDTESTDATA("../src/i18n/da.json")).absolutePath());
            QCoreApplication::installTranslator(&translator);
            const auto removeTranslator = qScopeGuard([&] { QCoreApplication::removeTranslator(&translator); });
            QVERIFY(backend.tuneChannelById(cid));
            QTRY_VERIFY(backend.errorText().contains(QStringLiteral("Den lokale fil er uden for den tilladte mediemappe")));
            QCOMPARE(backend.findSmartChannel(cid)->cursor, 0);
            backend.connectors()->setLocalMediaEnabled(false);
            QVERIFY(backend.tuneChannelById(cid));
            QTRY_COMPARE(backend.errorText(), QStringLiteral("Afspilning af lokale medier er slået fra i Indstillinger"));
            QCOMPARE(backend.findSmartChannel(cid)->cursor, 0);
        }

        // 5. Tier 1 SessionBatchGrant MCP tools + Verified AuthorityGrantV1 remote mesh intents (and fail-closed)
        {
            const QString vaultRoot = root.filePath("v-root");
            QVERIFY(QDir().mkpath(vaultRoot));
            const QString clipA = vaultRoot + QStringLiteral("/dj_set_a.mp4");
            QVERIFY(write(clipA, "dj-set-wave32-payload"));
            const QString shaA = QString(64, QLatin1Char('e'));
            QVERIFY(write(vaultRoot + QStringLiteral("/vault-registry.json"),
                          QJsonDocument(QJsonObject{
                              {QStringLiteral("updatedAt"), QStringLiteral("2026-12-25T00:00:00Z")},
                              {QStringLiteral("videos"), QJsonArray{
                                  QJsonObject{{QStringLiteral("id"), QStringLiteral("ve")},
                                              {QStringLiteral("sha256"), shaA},
                                              {QStringLiteral("title"), QStringLiteral("DJ Set A")},
                                              {QStringLiteral("project"), QStringLiteral("djmix")},
                                              {QStringLiteral("vaultPath"), clipA},
                                              {QStringLiteral("filePath"), clipA},
                                              {QStringLiteral("ocmeStatus"), QStringLiteral("not_uploaded")}},
                              }},
                          }).toJson()));

            const QByteArray prevVaultEnv = qgetenv("OMARCHY_VAULT_ROOT");
            qputenv("OMARCHY_VAULT_ROOT", vaultRoot.toUtf8());
            const auto restoreVaultEnv = qScopeGuard([&] {
                if (prevVaultEnv.isNull())
                    qunsetenv("OMARCHY_VAULT_ROOT");
                else
                    qputenv("OMARCHY_VAULT_ROOT", prevVaultEnv);
            });

            Backend backend(root.filePath("a2a-cfg"));
            LocalVaultManager vault(&backend);
            vault.setPrivacyLockDir(root.filePath("v-locks"));
            QCOMPARE(vault.totalCount(), 1);

            BezzController bezz(&backend, root.filePath("a2a-st"), root.filePath("a2a-dt"), true, true);
            LinkedPlaylistManager linked(&backend, &vault, root.filePath("a2a-lp"));
            bezz.setVaultManager(&vault);
            bezz.setLinkedPlaylistManager(&linked);
            bezz.setPrivacyLockDir(root.filePath("v-locks"));
            bezz.setDrivingMode(QStringLiteral("codrive"));

            auto *gs = bezz.activeGrantStore();
            const auto *signer = bezz.activeSigner();
            QVERIFY(gs && signer && signer->isValid());

            // 5a. Remote mesh vault.list without chain -> fails closed with remote_mesh_approval_required
            const QJsonObject noChain = bezz.handleA2aVaultIntent(
                QJsonObject{
                    {QStringLiteral("schema"), QStringLiteral("omarchy.a2a-vault-intent/v1")},
                    {QStringLiteral("action"), QStringLiteral("vault.list")},
                },
                /*fromRemoteMesh=*/true);
            QVERIFY(!noChain.value(QStringLiteral("ok")).toBool());
            QCOMPARE(noChain.value(QStringLiteral("error")).toString(), QStringLiteral("remote_mesh_approval_required"));

            // 5b. Untrusted forged signer -> fails closed
            const ReceiptSigner rogueSigner = ReceiptSigner::generateEphemeral(QStringLiteral("did:omarchy:rogue:1"));
            AuthorityGrantV1 forged;
            forged.grantId = QStringLiteral("ag_forged_1");
            forged.delegator = rogueSigner.signerDid();
            forged.delegate = QStringLiteral("did:omarchy:agent:squircle:nabu");
            forged.audience = QStringLiteral("omarchy-rocks");
            forged.scopes = {QStringLiteral("a2a.intent:vault.list")};
            forged.issuedAtMs = QDateTime::currentMSecsSinceEpoch();
            forged.expiresAtMs = forged.issuedAtMs + 60000;
            forged.issuedAtIso = QDateTime::fromMSecsSinceEpoch(forged.issuedAtMs, QTimeZone::utc()).toString(Qt::ISODateWithMs);
            forged.expiresAtIso = QDateTime::fromMSecsSinceEpoch(forged.expiresAtMs, QTimeZone::utc()).toString(Qt::ISODateWithMs);
            forged = DelegationChainVerifier::signGrant(forged, rogueSigner);
            const QJsonObject forgedRes = bezz.handleA2aVaultIntent(
                QJsonObject{
                    {QStringLiteral("schema"), QStringLiteral("omarchy.a2a-vault-intent/v1")},
                    {QStringLiteral("action"), QStringLiteral("vault.list")},
                    {QStringLiteral("authority_grant_chain"), QJsonArray{forged.toJson()}},
                },
                /*fromRemoteMesh=*/true);
            QVERIFY(!forgedRes.value(QStringLiteral("ok")).toBool());

            // 5c. Wrong audience -> fails closed with audience_mismatch
            MintHandbackGrantRequest badAudReq;
            badAudReq.delegateDid = QStringLiteral("did:omarchy:agent:squircle:nabu");
            badAudReq.audience = QStringLiteral("squircle:nabu");
            badAudReq.scopes = {QStringLiteral("a2a.intent:vault.list")};
            badAudReq.maxOps = 2;
            const auto badAudGrant = gs->mintAttenuatedHandbackGrant(badAudReq, *signer);
            QVERIFY(badAudGrant.has_value());
            const QJsonObject badAudRes = bezz.handleA2aVaultIntent(
                QJsonObject{
                    {QStringLiteral("schema"), QStringLiteral("omarchy.a2a-vault-intent/v1")},
                    {QStringLiteral("action"), QStringLiteral("vault.list")},
                    {QStringLiteral("authority_grant_chain"), QJsonArray{badAudGrant->toJson()}},
                },
                /*fromRemoteMesh=*/true);
            QVERIFY(!badAudRes.value(QStringLiteral("ok")).toBool());
            QCOMPARE(badAudRes.value(QStringLiteral("error")).toString(), QStringLiteral("audience_mismatch"));

            // 5d. Valid signed AuthorityGrantV1 chain (maxOps=2): 2 calls succeed, 3rd exhausts budget!
            MintHandbackGrantRequest okReq;
            okReq.delegateDid = QStringLiteral("did:omarchy:agent:squircle:nabu");
            okReq.audience = QStringLiteral("omarchy-rocks");
            okReq.scopes = {QStringLiteral("a2a.intent:vault.list")};
            okReq.maxOps = 2;
            const QJsonObject operation{{"schema", "omarchy.a2a-vault-intent/v1"}, {"action", "vault.list"}};
            const auto canonical = JcsCanonicalizer::canonicalize(QJsonObject{
                {"context_id", "personal"}, {"sender_did", okReq.delegateDid},
                {"recipient_did", signer->signerDid()}, {"intent", operation},
            });
            QVERIFY(canonical.has_value());
            okReq.txnContextHash = sha256Hex(*canonical);
            const auto okGrant = gs->mintAttenuatedHandbackGrant(okReq, *signer);
            QVERIFY(okGrant.has_value());

            const QJsonObject validIntent{
                {QStringLiteral("schema"), QStringLiteral("omarchy.a2a-vault-intent/v1")},
                {QStringLiteral("action"), QStringLiteral("vault.list")},
                {QStringLiteral("authority_grant_chain"), QJsonArray{okGrant->toJson()}},
            };
            // Direct calls cannot manufacture verified transport metadata.
            QJsonObject unverified = validIntent;
            unverified.insert("sender_did", okReq.delegateDid);
            unverified.insert("assurance_rung", 3);
            unverified.insert("txn_context_hash", okReq.txnContextHash);
            QCOMPARE(bezz.handleA2aVaultIntent(unverified, true).value("error").toString(),
                     QStringLiteral("remote_mesh_sender_unverified"));

            const QString socket = root.filePath("vault-mesh.sock");
            std::mutex inboxMu;
            QJsonObject incoming;
            QJsonObject response;
            QObject worker;
            QThread thread;
            worker.moveToThread(&thread);
            thread.start();
            UnixJsonRpcServer *server = nullptr;
            bool listening = false;
            QMetaObject::invokeMethod(&worker, [&] {
                server = new UnixJsonRpcServer(kDefaultMaxJsonRpcFrameBytes, &worker);
                server->setRequestHandler([&](const QString &method, const QJsonValue &params,
                                               const QJsonValue &id, const PeerProvenance &) {
                    std::lock_guard<std::mutex> lk(inboxMu);
                    if (method == "mesh.poll")
                        return makeJsonRpcResult(id, QJsonObject{{"messages", QJsonArray{incoming}}});
                    if (method == "mesh.send") {
                        const auto body = params.toObject().value("payload").toObject().value("body").toString();
                        response = QJsonDocument::fromJson(body.toUtf8()).object();
                    }
                    return makeJsonRpcResult(id, QJsonObject{{"ok", true}, {"effective_tier", "standard"}});
                });
                listening = server->listen(socket);
            }, Qt::BlockingQueuedConnection);
            const auto stopped = qScopeGuard([&] {
                QMetaObject::invokeMethod(&worker, [&] {
                    server->stop();
                    delete server;
                }, Qt::BlockingQueuedConnection);
                thread.quit();
                thread.wait();
            });
            QVERIFY(listening);
            bezz.setMeshSocketPath(socket);
            int messageNumber = 0;
            auto deliver = [&](const QJsonObject &request, const QString &sender, int rung = 2,
                               const QString &context = QStringLiteral("personal")) -> QJsonObject {
                {
                    std::lock_guard<std::mutex> lk(inboxMu);
                    response = {};
                    incoming = QJsonObject{
                        {"message_id", QStringLiteral("msg_%1").arg(++messageNumber)},
                        {"sender_did", sender}, {"recipient_did", signer->signerDid()},
                        {"context_id", context}, {"assurance_rung", rung},
                        {"payload", QJsonObject{{"body", QString::fromUtf8(QJsonDocument(request).toJson(QJsonDocument::Compact))}}},
                    };
                }
                if (bezz.processMeshVaultInbox() != 1)
                    return {};
                std::lock_guard<std::mutex> lk(inboxMu);
                return response;
            };

            // Neither transport mismatches nor an altered transaction consume the budget.
            QCOMPARE(deliver(validIntent, okReq.delegateDid, 0).value("error").toString(),
                     QStringLiteral("remote_mesh_sender_unverified"));
            QCOMPARE(deliver(validIntent, "did:omarchy:other").value("error").toString(),
                     QStringLiteral("remote_mesh_sender_unverified"));
            QCOMPARE(deliver(validIntent, okReq.delegateDid, 2, "work").value("error").toString(),
                     QStringLiteral("remote_mesh_context_mismatch"));
            QJsonObject changed = validIntent;
            changed.insert("limit", 99);
            changed.insert("txn_context_hash", okReq.txnContextHash);
            QCOMPARE(deliver(changed, okReq.delegateDid).value("error").toString(),
                     QStringLiteral("txn_context_hash_mismatch"));
            changed.remove("txn_context_hash");
            QCOMPARE(deliver(changed, okReq.delegateDid).value("error").toString(),
                     QStringLiteral("expected_txn_context_hash_mismatch"));
            const auto call1 = deliver(validIntent, okReq.delegateDid);
            QVERIFY2(call1.value("ok").toBool(), qPrintable(call1.value("error").toString()));
            QCOMPARE(call1.value("returnedCount").toInt(), 1);
            QVERIFY(deliver(validIntent, okReq.delegateDid).value("ok").toBool());
            QCOMPARE(deliver(validIntent, okReq.delegateDid).value("error").toString(),
                     QStringLiteral("grant_budget_exhausted"));

            // 5e. Revocation blocks a matching sender, scope, context and transaction.
            MintHandbackGrantRequest revReq = okReq;
            revReq.maxOps = 3;
            const auto revGrant = gs->mintAttenuatedHandbackGrant(revReq, *signer);
            QVERIFY(revGrant.has_value());
            QVERIFY(gs->revokeGrant(revGrant->grantId, QStringLiteral("test_revoke"), signer).ok);
            QJsonObject revoked = operation;
            revoked.insert("authority_grant_chain", QJsonArray{revGrant->toJson()});
            const auto revRes = deliver(revoked, okReq.delegateDid);
            QVERIFY(!revRes.value("ok").toBool());
            QVERIFY(!revRes.value("error").toString().isEmpty());

            // 5f. Tier 1 SessionBatchGrant MCP tool (`bezz_playlist_link_sync`) vs Tier 2 (`bezz_publish_playlist`)
            PeerProvenance mcpCaller = PeerProvenance::inspectPid(::getpid(), ::geteuid(), -1, ::getgid(), true);
            mcpCaller.verified = true;
            mcpCaller.isTrustedUiScope = false;

            const QJsonObject noBatchCall = bezz.embeddedDaemon()->dispatchMcpRpc(
                QJsonObject{
                    {QStringLiteral("jsonrpc"), QStringLiteral("2.0")},
                    {QStringLiteral("id"), 10},
                    {QStringLiteral("method"), QStringLiteral("tools/call")},
                    {QStringLiteral("params"), QJsonObject{
                        {QStringLiteral("name"), QStringLiteral("bezz_playlist_link_sync")},
                        {QStringLiteral("arguments"), QJsonObject{{QStringLiteral("playlistId"), QStringLiteral("pl_missing")}}},
                    }},
                },
                mcpCaller, QStringLiteral("2026-07-28"));
            QVERIFY(noBatchCall.value(QStringLiteral("result")).toObject().value(QStringLiteral("isError")).toBool());
            const QString noBatchText = noBatchCall.value(QStringLiteral("result")).toObject()
                                            .value(QStringLiteral("content")).toArray().first().toObject()
                                            .value(QStringLiteral("text")).toString();
            QVERIFY2(noBatchText.contains(QStringLiteral("authority_grant_chain_missing"))
                         || noBatchText.contains(QStringLiteral("exception_gate_required")),
                     qPrintable(noBatchText));

            // Mint a Tier 1 batch grant for mcp.tool:bezz_playlist_link_sync (maxOps=1): 1st passes gate!
            MintHandbackGrantRequest batchReq;
            batchReq.delegateDid = QStringLiteral("did:omarchy:agent:squircle:nabu");
            batchReq.audience = QStringLiteral("omarchy-rocks");
            batchReq.scopes = {QStringLiteral("mcp.tool:bezz_playlist_link_sync")};
            batchReq.maxOps = 1;
            const auto batchGrant = gs->mintAttenuatedHandbackGrant(batchReq, *signer);
            QVERIFY(batchGrant.has_value());

            const QJsonObject withBatchCall = bezz.embeddedDaemon()->dispatchMcpRpc(
                QJsonObject{
                    {QStringLiteral("jsonrpc"), QStringLiteral("2.0")},
                    {QStringLiteral("id"), 11},
                    {QStringLiteral("method"), QStringLiteral("tools/call")},
                    {QStringLiteral("params"), QJsonObject{
                        {QStringLiteral("name"), QStringLiteral("bezz_playlist_link_sync")},
                        {QStringLiteral("arguments"), QJsonObject{{QStringLiteral("playlistId"), QStringLiteral("pl_missing")}}},
                        {QStringLiteral("_meta"), QJsonObject{
                            {QStringLiteral("authority_grant_chain"), QJsonArray{batchGrant->toJson()}},
                        }},
                    }},
                },
                mcpCaller, QStringLiteral("2026-07-28"));
            const QString batchText = withBatchCall.value(QStringLiteral("result")).toObject()
                                          .value(QStringLiteral("content")).toArray().first().toObject()
                                          .value(QStringLiteral("text")).toString();
            // Passed gate and reached tool execution (not blocked by exception_gate_required)!
            QVERIFY2(!batchText.contains(QStringLiteral("exception_gate_required")), qPrintable(batchText));
            QVERIFY2(!batchText.contains(QStringLiteral("TASK_STATE_AUTH_REQUIRED")), qPrintable(batchText));

            // A completed sync already requires fresh approval for sensitive reads.
            const auto sensitive = bezz.embeddedDaemon()->dispatchMcpRpc(
                QJsonObject{{"jsonrpc", "2.0"}, {"id", 19}, {"method", "tools/call"},
                            {"params", QJsonObject{{"name", "bezz_vault_list"}, {"arguments", QJsonObject{}}}}},
                mcpCaller, QStringLiteral("2026-07-28"));
            const auto content = sensitive.value("result").toObject().value("content").toArray();
            QVERIFY(!content.isEmpty());
            QVERIFY(QJsonDocument::fromJson(content.first().toObject().value("text").toString().toUtf8())
                        .object().value("taint_escalated").toBool());

            // 2nd call fails closed (budget exhausted & post-gate tainted)!
            const QJsonObject exhaustedCall = bezz.embeddedDaemon()->dispatchMcpRpc(
                QJsonObject{
                    {QStringLiteral("jsonrpc"), QStringLiteral("2.0")},
                    {QStringLiteral("id"), 12},
                    {QStringLiteral("method"), QStringLiteral("tools/call")},
                    {QStringLiteral("params"), QJsonObject{
                        {QStringLiteral("name"), QStringLiteral("bezz_playlist_link_sync")},
                        {QStringLiteral("arguments"), QJsonObject{{QStringLiteral("playlistId"), QStringLiteral("pl_missing")}}},
                        {QStringLiteral("_meta"), QJsonObject{
                            {QStringLiteral("authority_grant_chain"), QJsonArray{batchGrant->toJson()}},
                        }},
                    }},
                },
                mcpCaller, QStringLiteral("2026-07-28"));
            const QString exhaustedText = exhaustedCall.value(QStringLiteral("result")).toObject()
                                              .value(QStringLiteral("content")).toArray().first().toObject()
                                              .value(QStringLiteral("text")).toString();
            QVERIFY2(exhaustedText.contains(QStringLiteral("grant_budget_exhausted"))
                         || exhaustedText.contains(QStringLiteral("exception_gate_required")),
                     qPrintable(exhaustedText));

            // Tier 2 bezz_publish_playlist stays strictly ExceptionGate even with a batch grant!
            MintHandbackGrantRequest pubReq;
            pubReq.delegateDid = QStringLiteral("did:omarchy:agent:squircle:nabu");
            pubReq.audience = QStringLiteral("omarchy-rocks");
            pubReq.scopes = {QStringLiteral("mcp.tool:bezz_publish_playlist")};
            pubReq.maxOps = 5;
            const auto pubGrant = gs->mintAttenuatedHandbackGrant(pubReq, *signer);
            QVERIFY(pubGrant.has_value());
            const QJsonObject pubBlocked = bezz.embeddedDaemon()->dispatchMcpRpc(
                QJsonObject{
                    {QStringLiteral("jsonrpc"), QStringLiteral("2.0")},
                    {QStringLiteral("id"), 13},
                    {QStringLiteral("method"), QStringLiteral("tools/call")},
                    {QStringLiteral("params"), QJsonObject{
                        {QStringLiteral("name"), QStringLiteral("bezz_publish_playlist")},
                        {QStringLiteral("arguments"), QJsonObject{{QStringLiteral("channelId"), QStringLiteral("sc1")}, {QStringLiteral("confirmed"), true}}},
                        {QStringLiteral("_meta"), QJsonObject{
                            {QStringLiteral("authority_grant_chain"), QJsonArray{pubGrant->toJson()}},
                        }},
                    }},
                },
                mcpCaller, QStringLiteral("2026-07-28"));
            QVERIFY(pubBlocked.value(QStringLiteral("result")).toObject().value(QStringLiteral("isError")).toBool());
            const QString pubText = pubBlocked.value(QStringLiteral("result")).toObject()
                                        .value(QStringLiteral("content")).toArray().first().toObject()
                                        .value(QStringLiteral("text")).toString();
            QVERIFY2(pubText.contains(QStringLiteral("exception_gate_required"))
                         || pubText.contains(QStringLiteral("TASK_STATE_AUTH_REQUIRED")),
                     qPrintable(pubText));

            // Offline only: resolve the pending publish once and observe the async
            // handler's real enrollment failure, never an unknown-tool fallback.
            QVERIFY(!backend.enrolled());
            const QString publishId = QJsonDocument::fromJson(pubText.toUtf8()).object().value("challenge_id").toString();
            QVERIFY(!publishId.isEmpty());
            auto *gate = bezz.activeActionGate();
            const auto publishChallenge = gate->getChallenge(publishId);
            QVERIFY(publishChallenge.has_value());
            PeerProvenance trusted = mcpCaller;
            trusted.isTrustedUiScope = true;
            const QJsonObject request{{"challenge_id", publishId}, {"nonce", publishChallenge->nonce}, {"decision", "approve"}};
            QTest::qWait(430);
            const auto approval = bezz.embeddedDaemon()->dispatchControlRpc("gate.resolve", request, 14, trusted);
            QVERIFY(approval.value("result").toObject().value("retry_required").toBool());
            QVERIFY(!approval.value("result").toObject().contains("execution"));
            const QJsonObject params{
                {"name", "bezz_publish_playlist"}, {"arguments", QJsonObject{{"channelId", "sc1"}, {"confirmed", true}}},
                {"_meta", QJsonObject{{"io.omarchy/exceptionGateChallengeId", publishId}}},
            };
            const QJsonObject retry{{"jsonrpc", "2.0"}, {"id", 16}, {"method", "tools/call"}, {"params", params}};
            const auto result = bezz.embeddedDaemon()->dispatchMcpRpc(retry, mcpCaller, QStringLiteral("2026-07-28"));
            const auto items = result.value("result").toObject().value("content").toArray();
            QVERIFY(!items.isEmpty());
            const auto execution = QJsonDocument::fromJson(items.first().toObject().value("text").toString().toUtf8()).object();
            QCOMPARE(execution.value("error").toString(), QStringLiteral("enrollment_required"));
            QVERIFY(!execution.value("ok").toBool());
            QVERIFY(bezz.embeddedDaemon()->dispatchControlRpc("gate.resolve", request, 15, trusted).contains("error"));
            QVERIFY(bezz.embeddedDaemon()->dispatchMcpRpc(retry, mcpCaller, QStringLiteral("2026-07-28")).contains("error"));
            QVERIFY(!gate->checkMcpToolCallSpoofGuard(GateTier::ExceptionGate, "bezz_publish_playlist", {}, mcpCaller,
                                                     publishId, publishChallenge->proposalDigest).allowed);

        }
    }
};

QTEST_MAIN(AimvcTests)
#include "aimvc_tests.moc"
