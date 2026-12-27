#include "upload/creator_upload_manager.h"

#include <QClipboard>
#include <QDateTime>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QGuiApplication>
#include <QJsonArray>
#include <QJsonDocument>
#include <QMetaObject>
#include <QNetworkAccessManager>
#include <QNetworkReply>
#include <QNetworkRequest>
#include <QProcess>
#include <QRegularExpression>
#include <QSet>
#include <QTemporaryFile>
#include <QThread>
#include <QUrl>
#include <QUrlQuery>
#include <QtMath>

#include <cmath>
#include <openssl/evp.h>

#include "backend.h"

namespace {

constexpr const char *kUploadUserAgent = "OmarchyRocks/2.4.1";
constexpr int kMaxUploadSplitRows = 25;

QString normalizeEtag(const QByteArray &raw) {
    QString s = QString::fromLatin1(raw).trimmed();
    if (s.startsWith(QLatin1Char('"')) && s.endsWith(QLatin1Char('"')) && s.size() >= 2)
        s = s.mid(1, s.size() - 2);
    return s;
}

QString deriveDisplayNameFromEmail(const QString &email) {
    const QString local = email.section(QLatin1Char('@'), 0, 0);
    QString cleaned = local;
    static const QRegularExpression sepRe(QStringLiteral("[._+-]+"));
    cleaned.replace(sepRe, QStringLiteral(" "));
    static const QRegularExpression badRe(QStringLiteral("[^a-zA-Z0-9 ]+"));
    cleaned.remove(badRe);
    cleaned = cleaned.trimmed();
    if (cleaned.size() < 2)
        return QStringLiteral("OCME Creator");
    const QStringList words = cleaned.split(QRegularExpression(QStringLiteral("\\s+")), Qt::SkipEmptyParts);
    QStringList titled;
    for (const QString &w : words)
        titled << (w.left(1).toUpper() + w.mid(1));
    return titled.join(QLatin1Char(' ')).left(80);
}

struct VideoProbeResult {
    double durationSec = 0.0;
    int width = 0;
    int height = 0;
    QString posterDataUrl;
};

VideoProbeResult probeVideoAndPoster(const QString &filePath, const std::atomic_bool *cancelled) {
    VideoProbeResult res;
    if (cancelled && cancelled->load(std::memory_order_acquire))
        return res;
    const QString safeInput = QStringLiteral("file:") + filePath;
    QProcess probe;
    probe.start(QStringLiteral("ffprobe"),
                {QStringLiteral("-v"), QStringLiteral("error"),
                 QStringLiteral("-protocol_whitelist"), QStringLiteral("file"),
                 QStringLiteral("-print_format"), QStringLiteral("json"),
                 QStringLiteral("-show_format"), QStringLiteral("-show_streams"),
                 safeInput});
    if (probe.waitForFinished(10000) && probe.exitStatus() == QProcess::NormalExit && probe.exitCode() == 0) {
        const QJsonObject root = QJsonDocument::fromJson(probe.readAllStandardOutput()).object();
        const QJsonObject fmt = root.value(QStringLiteral("format")).toObject();
        res.durationSec = fmt.value(QStringLiteral("duration")).toString().toDouble();
        const QJsonArray streams = root.value(QStringLiteral("streams")).toArray();
        for (const QJsonValue &v : streams) {
            const QJsonObject s = v.toObject();
            if (s.value(QStringLiteral("codec_type")).toString() == QStringLiteral("video")) {
                res.width = s.value(QStringLiteral("width")).toInt(0);
                res.height = s.value(QStringLiteral("height")).toInt(0);
                if (res.durationSec <= 0.0)
                    res.durationSec = s.value(QStringLiteral("duration")).toString().toDouble();
                break;
            }
        }
    }

    if (cancelled && cancelled->load(std::memory_order_acquire))
        return res;

    // Best-effort poster frame JPEG at 10% into the video (capped at 720p, <= 500 KB).
    QTemporaryFile tmpJpg;
    tmpJpg.setFileTemplate(QDir::tempPath() + QStringLiteral("/aimvc-poster-XXXXXX.jpg"));
    if (tmpJpg.open()) {
        const QString outPath = tmpJpg.fileName();
        tmpJpg.close();
        const double seekSec = res.durationSec > 3.0 ? qMin(res.durationSec * 0.12, 12.0) : 0.0;
        QProcess ff;
        ff.start(QStringLiteral("ffmpeg"),
                 {QStringLiteral("-y"),
                  QStringLiteral("-protocol_whitelist"), QStringLiteral("file"),
                  QStringLiteral("-ss"), QString::number(seekSec, 'f', 2),
                  QStringLiteral("-i"), safeInput,
                  QStringLiteral("-frames:v"), QStringLiteral("1"),
                  QStringLiteral("-vf"), QStringLiteral("scale='min(1280,iw)':-2"),
                  QStringLiteral("-q:v"), QStringLiteral("4"),
                  outPath});
        if (ff.waitForFinished(12000) && ff.exitStatus() == QProcess::NormalExit && ff.exitCode() == 0) {
            QFile img(outPath);
            if (img.open(QIODevice::ReadOnly)) {
                const QByteArray bytes = img.readAll();
                if (!bytes.isEmpty() && bytes.size() <= 4 * 1024 * 1024) {
                    res.posterDataUrl = QStringLiteral("data:image/jpeg;base64,") + QString::fromLatin1(bytes.toBase64());
                }
            }
        }
        QFile::remove(outPath);
    }
    return res;
}

QNetworkRequest makeGatewayRequest(const QUrl &url, const QString &accessToken, int timeoutMs = 20000) {
    QNetworkRequest req(url);
    req.setAttribute(QNetworkRequest::RedirectPolicyAttribute, QNetworkRequest::ManualRedirectPolicy);
    req.setHeader(QNetworkRequest::ContentTypeHeader, QStringLiteral("application/json; charset=utf-8"));
    req.setHeader(QNetworkRequest::UserAgentHeader, QString::fromLatin1(kUploadUserAgent));
    req.setRawHeader("Accept", "application/json");
    if (!accessToken.isEmpty())
        req.setRawHeader("Authorization", QByteArray("Bearer ") + accessToken.toUtf8());
    req.setTransferTimeout(timeoutMs);
    return req;
}

QString extractApiError(const QByteArray &body, int httpStatus, const QString &fallback) {
    const QJsonObject obj = QJsonDocument::fromJson(body).object();
    const QString err = obj.value(QStringLiteral("error")).toString().trimmed();
    if (!err.isEmpty())
        return err;
    const QString msg = obj.value(QStringLiteral("message")).toString().trimmed();
    if (!msg.isEmpty())
        return msg;
    return httpStatus > 0 ? QStringLiteral("%1 (HTTP %2)").arg(fallback).arg(httpStatus) : fallback;
}

} // namespace

CreatorUploadManager::CreatorUploadManager(Backend *backend, QObject *parent)
    : QObject(parent), m_backend(backend), m_lifecycle(std::make_shared<LifecycleGuard>()) {
    m_lifecycle->owner = this;
    m_finalizePollTimer.setInterval(2000);
    connect(&m_finalizePollTimer, &QTimer::timeout, this, &CreatorUploadManager::pollAsyncFinalizeJob);
    if (m_backend) {
        connect(m_backend, &Backend::enrollmentChanged, this, [this] {
            if (m_splitAllocations.isEmpty())
                resetSplitSheet();
        });
    }
    resetSplitSheet();
}

CreatorUploadManager::~CreatorUploadManager() {
    {
        std::lock_guard<std::mutex> lock(m_lifecycle->mutex);
        m_lifecycle->destroyed.store(true, std::memory_order_release);
        m_lifecycle->owner = nullptr;
    }
    ++m_opGen;
    m_finalizePollTimer.stop();
    if (m_activeReply)
        m_activeReply->abort();
    if (m_finalizePollReply)
        m_finalizePollReply->abort();
    if (m_probeThread && m_probeThread->isRunning())
        m_probeThread->wait(3000);
}

QString CreatorUploadManager::resolvedGatewayBase() const {
    if (m_backend && !m_backend->ricGatewayUrl().trimmed().isEmpty()) {
        QString u = m_backend->ricGatewayUrl().trimmed();
        while (u.endsWith(QLatin1Char('/')))
            u.chop(1);
        const QUrl parsed(u);
        const QString scheme = parsed.scheme().toLower();
        const QString host = parsed.host().toLower();
        const bool isLoopback = (host == QStringLiteral("127.0.0.1") || host == QStringLiteral("localhost"));
        if (parsed.isValid() && (scheme == QStringLiteral("https") || (scheme == QStringLiteral("http") && isLoopback)))
            return u;
    }
    const QString origin = m_backend ? Backend::resolveOrigin(m_backend->mvcOrigin()) : Backend::defaultMvcOrigin();
    const bool isDev = origin.contains(QStringLiteral("dev.")) || origin.contains(QStringLiteral("127.0.0.1"))
                       || origin.contains(QStringLiteral("localhost"));
    return isDev ? QStringLiteral("https://gateway-dev.theric.link") : QStringLiteral("https://gateway.theric.link");
}

QString CreatorUploadManager::cubicubeLaunchUrl() const {
    const bool isDev = resolvedGatewayBase().contains(QStringLiteral("gateway-dev."));
    return isDev
               ? QStringLiteral("https://dev.cubicube.com/auth?utm_source=aimvc-omarchy&utm_medium=upload&utm_campaign=post_publish_cubicube")
               : QStringLiteral("https://cubicube.com/auth?utm_source=aimvc-omarchy&utm_medium=upload&utm_campaign=post_publish_cubicube");
}

int CreatorUploadManager::selectedShowrunnerCount() const {
    int count = 0;
    for (const QVariant &v : m_showrunnerSites) {
        if (v.toMap().value(QStringLiteral("selected")).toBool())
            ++count;
    }
    return count;
}

QString CreatorUploadManager::fileSizeLabel() const {
    if (m_fileSize <= 0)
        return {};
    const double mb = static_cast<double>(m_fileSize) / (1024.0 * 1024.0);
    if (mb >= 1024.0)
        return QStringLiteral("%1 GB").arg(mb / 1024.0, 0, 'f', 2);
    return QStringLiteral("%1 MB").arg(mb, 0, 'f', 1);
}

QString CreatorUploadManager::computeFileSha256Hex(const QString &filePath) {
    QFile f(filePath);
    if (!f.open(QIODevice::ReadOnly))
        return {};
    EVP_MD_CTX *ctx = EVP_MD_CTX_new();
    if (!ctx)
        return {};
    if (EVP_DigestInit_ex(ctx, EVP_sha256(), nullptr) != 1) {
        EVP_MD_CTX_free(ctx);
        return {};
    }
    QByteArray buf(1024 * 1024, Qt::Uninitialized);
    while (!f.atEnd()) {
        const qint64 n = f.read(buf.data(), buf.size());
        if (n < 0) {
            EVP_MD_CTX_free(ctx);
            return {};
        }
        if (n > 0 && EVP_DigestUpdate(ctx, buf.constData(), static_cast<size_t>(n)) != 1) {
            EVP_MD_CTX_free(ctx);
            return {};
        }
    }
    unsigned char digest[EVP_MAX_MD_SIZE];
    unsigned int digestLen = 0;
    const bool ok = EVP_DigestFinal_ex(ctx, digest, &digestLen) == 1;
    EVP_MD_CTX_free(ctx);
    if (!ok || digestLen != 32)
        return {};
    return QString::fromLatin1(QByteArray(reinterpret_cast<const char *>(digest), static_cast<int>(digestLen)).toHex());
}

QString CreatorUploadManager::detectMimeType(const QString &filePath) {
    const QString ext = QFileInfo(filePath).suffix().toLower();
    if (ext == QStringLiteral("mp4") || ext == QStringLiteral("m4v"))
        return QStringLiteral("video/mp4");
    if (ext == QStringLiteral("mov"))
        return QStringLiteral("video/quicktime");
    if (ext == QStringLiteral("webm"))
        return QStringLiteral("video/webm");
    if (ext == QStringLiteral("avi"))
        return QStringLiteral("video/x-msvideo");
    if (ext == QStringLiteral("mkv"))
        return QStringLiteral("video/x-matroska");
    return {};
}

QStringList CreatorUploadManager::parseKeywordsCsv(const QString &csv) {
    QStringList out;
    QSet<QString> seen;
    for (const QString &raw : csv.split(QRegularExpression(QStringLiteral("[,;\\n]+")), Qt::SkipEmptyParts)) {
        const QString clean = raw.trimmed().left(48);
        const QString key = clean.toLower();
        if (!clean.isEmpty() && !seen.contains(key)) {
            seen.insert(key);
            out.append(clean);
            if (out.size() >= 15)
                break;
        }
    }
    return out;
}

bool CreatorUploadManager::validateSplitAllocations(const QVariantList &allocations,
                                                    double *sumOut, QString *errorOut) {
    static const QRegularExpression emailRe(QStringLiteral("^[^\\s@]+@[^\\s@]+\\.[^\\s@]+$"));
    if (allocations.isEmpty()) {
        if (sumOut) *sumOut = 0.0;
        if (errorOut) *errorOut = QStringLiteral("At least one creator allocation is required.");
        return false;
    }
    double sum = 0.0;
    QSet<QString> emails;
    for (const QVariant &v : allocations) {
        const QVariantMap row = v.toMap();
        const QString email = row.value(QStringLiteral("creatorEmail")).toString().trimmed().toLower();
        bool pctOk = false;
        const double pct = row.value(QStringLiteral("percentage")).toDouble(&pctOk);
        if (!pctOk) {
            if (sumOut) *sumOut = sum;
            if (errorOut) *errorOut = QStringLiteral("Each split share must be between 0.01% and 100%.");
            return false;
        }
        const QString role = row.value(QStringLiteral("role")).toString().trimmed().toLower();
        if (!emailRe.match(email).hasMatch()) {
            if (sumOut) *sumOut = sum;
            if (errorOut) *errorOut = QStringLiteral("Every collaborator needs a valid email address.");
            return false;
        }
        if (emails.contains(email)) {
            if (sumOut) *sumOut = sum;
            if (errorOut) *errorOut = QStringLiteral("Duplicate collaborator email: %1").arg(email);
            return false;
        }
        emails.insert(email);
        if (!std::isfinite(pct) || pct <= 0.0 || pct > 100.0) {
            if (sumOut) *sumOut = sum;
            if (errorOut) *errorOut = QStringLiteral("Each split share must be between 0.01% and 100%.");
            return false;
        }
        if (role != QStringLiteral("primary") && role != QStringLiteral("collaborator")
            && role != QStringLiteral("featured")) {
            if (sumOut) *sumOut = sum;
            if (errorOut) *errorOut = QStringLiteral("Invalid collaborator role.");
            return false;
        }
        sum += pct;
    }
    if (sumOut) *sumOut = sum;
    if (std::abs(sum - 100.0) > 0.001) {
        if (errorOut) {
            *errorOut = QStringLiteral("Split sheet total is %1% — must equal exactly 100%.")
                            .arg(QString::number(sum, 'f', 2));
        }
        return false;
    }
    if (errorOut)
        errorOut->clear();
    return true;
}

QJsonObject CreatorUploadManager::buildPublishPayload(const QString &title, const QString &description,
                                                      const QString &genre, const QStringList &keywords,
                                                      const QVariantList &allocations) {
    QJsonObject root;
    root.insert(QStringLiteral("title"), title.trimmed());
    if (!description.trimmed().isEmpty())
        root.insert(QStringLiteral("description"), description.trimmed());
    root.insert(QStringLiteral("genre"), genre.trimmed().isEmpty() ? QStringLiteral("music_video") : genre.trimmed());
    QJsonArray kwArr;
    for (const QString &k : keywords)
        kwArr.append(k);
    if (!kwArr.isEmpty())
        root.insert(QStringLiteral("keywords"), kwArr);
    root.insert(QStringLiteral("surfaceClass"), QStringLiteral("personal_upload"));

    QJsonArray allocArr;
    for (const QVariant &v : allocations) {
        const QVariantMap row = v.toMap();
        QJsonObject a;
        a.insert(QStringLiteral("creatorEmail"), row.value(QStringLiteral("creatorEmail")).toString().trimmed().toLower());
        const QString cname = row.value(QStringLiteral("creatorName")).toString().trimmed();
        if (!cname.isEmpty())
            a.insert(QStringLiteral("creatorName"), cname);
        const QString cdid = row.value(QStringLiteral("creatorDid")).toString().trimmed();
        if (!cdid.isEmpty())
            a.insert(QStringLiteral("creatorDid"), cdid);
        a.insert(QStringLiteral("percentage"), qRound(row.value(QStringLiteral("percentage")).toDouble() * 1000.0) / 1000.0);
        a.insert(QStringLiteral("role"), row.value(QStringLiteral("role")).toString().trimmed().toLower());
        allocArr.append(a);
    }
    QJsonObject splitObj;
    splitObj.insert(QStringLiteral("allocations"), allocArr);
    root.insert(QStringLiteral("splitSheet"), splitObj);
    return root;
}

QVariantList CreatorUploadManager::parseAndOrderShowrunnerSites(const QJsonArray &sitesArray,
                                                                const QSet<QString> &prevSelected,
                                                                bool applyDefaultSelection) {
    QVariantList preferred;
    QVariantList others;
    for (const QJsonValue &v : sitesArray) {
        const QJsonObject o = v.toObject();
        const QString status = o.value(QStringLiteral("status")).toString(QStringLiteral("active")).toLower();
        if (status != QStringLiteral("active"))
            continue;
        const QString siteDid = o.value(QStringLiteral("site_did")).toString(o.value(QStringLiteral("siteDid")).toString()).trimmed();
        const QString srDid = o.value(QStringLiteral("showrunner_did")).toString(o.value(QStringLiteral("showrunnerDid")).toString()).trimmed();
        const QString srSlug = o.value(QStringLiteral("showrunner_slug")).toString(o.value(QStringLiteral("showrunnerSlug")).toString()).trimmed();
        const QString domain = o.value(QStringLiteral("domain")).toString().trimmed();
        const QString name = o.value(QStringLiteral("name")).toString(domain.isEmpty() ? srSlug : domain).trimmed();
        if (siteDid.isEmpty())
            continue;
        const bool isDefault = domain.compare(QStringLiteral("omarchyrocks.com"), Qt::CaseInsensitive) == 0 ||
                               srSlug.compare(QStringLiteral("c26u"), Qt::CaseInsensitive) == 0;
        const bool selected = prevSelected.isEmpty() && applyDefaultSelection
                                  ? isDefault
                                  : prevSelected.contains(siteDid);
        const QVariantMap entry{
            {QStringLiteral("siteDid"), siteDid},
            {QStringLiteral("showrunnerDid"), srDid},
            {QStringLiteral("showrunnerSlug"), srSlug},
            {QStringLiteral("name"), name},
            {QStringLiteral("domain"), domain},
            {QStringLiteral("isDefault"), isDefault},
            {QStringLiteral("selected"), selected},
        };
        if (isDefault)
            preferred.append(entry);
        else
            others.append(entry);
    }
    preferred.append(others);
    return preferred;
}

QJsonObject CreatorUploadManager::buildPublishTargetPayload(const QString &siteDid, const QString &showrunnerDid,
                                                            const QString &showrunnerSlug,
                                                            const QStringList &cumulativePublishedSites) {
    QJsonObject obj;
    obj.insert(QStringLiteral("siteDid"), siteDid);
    obj.insert(QStringLiteral("showrunnerDid"), showrunnerDid);
    obj.insert(QStringLiteral("showrunnerSlug"), showrunnerSlug);
    obj.insert(QStringLiteral("action"), QStringLiteral("publish"));
    QJsonArray sitesArr;
    for (const QString &s : cumulativePublishedSites)
        sitesArr.append(s);
    obj.insert(QStringLiteral("publishedSites"), sitesArr);
    return obj;
}

void CreatorUploadManager::recomputeSplitValidation() {
    m_splitValid = validateSplitAllocations(m_splitAllocations, &m_splitTotalPercent, &m_splitError);
    emit splitSheetChanged();
}

void CreatorUploadManager::setPhaseState(const QString &phase, const QString &status, bool busy, const QString &error) {
    m_phase = phase;
    m_statusText = status;
    m_busy = busy;
    m_errorText = error;
    emit stateChanged();
}

void CreatorUploadManager::resetSplitSheet() {
    m_splitAllocations.clear();
    const QString selfEmail = m_backend ? m_backend->enrolledEmail().trimmed().toLower() : QString();
    const QString selfDid = m_backend ? m_backend->enrolledCreatorDid().trimmed() : QString();
    if (!selfEmail.isEmpty()) {
        m_splitAllocations.append(QVariantMap{
            {QStringLiteral("creatorEmail"), selfEmail},
            {QStringLiteral("creatorName"), deriveDisplayNameFromEmail(selfEmail)},
            {QStringLiteral("creatorDid"), selfDid},
            {QStringLiteral("percentage"), 100.0},
            {QStringLiteral("role"), QStringLiteral("primary")},
            {QStringLiteral("registered"), true},
            {QStringLiteral("isSelf"), true},
        });
    }
    recomputeSplitValidation();
}

bool CreatorUploadManager::addCollaborator(const QString &email, const QString &name,
                                           const QString &did, bool registered, const QString &role) {
    const QString cleanEmail = email.trimmed().toLower();
    static const QRegularExpression emailRe(QStringLiteral("^[^\\s@]+@[^\\s@]+\\.[^\\s@]+$"));
    if (!emailRe.match(cleanEmail).hasMatch() || m_splitAllocations.size() >= kMaxUploadSplitRows)
        return false;
    for (const QVariant &v : m_splitAllocations) {
        if (v.toMap().value(QStringLiteral("creatorEmail")).toString().compare(cleanEmail, Qt::CaseInsensitive) == 0)
            return false;
    }
    const QString cleanRole = (role == QStringLiteral("primary") || role == QStringLiteral("featured"))
                                  ? role
                                  : QStringLiteral("collaborator");
    const QString cleanName = name.trimmed().isEmpty() ? deriveDisplayNameFromEmail(cleanEmail) : name.trimmed();
    m_splitAllocations.append(QVariantMap{
        {QStringLiteral("creatorEmail"), cleanEmail},
        {QStringLiteral("creatorName"), cleanName},
        {QStringLiteral("creatorDid"), did.trimmed()},
        {QStringLiteral("percentage"), 0.0},
        {QStringLiteral("role"), cleanRole},
        {QStringLiteral("registered"), registered || !did.trimmed().isEmpty()},
        {QStringLiteral("isSelf"), false},
    });
    splitEvenly();
    return true;
}

void CreatorUploadManager::removeCollaborator(int index) {
    if (index < 0 || index >= m_splitAllocations.size() || m_splitAllocations.size() <= 1)
        return;
    if (m_splitAllocations.at(index).toMap().value(QStringLiteral("isSelf")).toBool())
        return;
    m_splitAllocations.removeAt(index);
    recomputeSplitValidation();
}

void CreatorUploadManager::updateCollaboratorPercent(int index, double percent) {
    if (index < 0 || index >= m_splitAllocations.size())
        return;
    QVariantMap row = m_splitAllocations.at(index).toMap();
    row.insert(QStringLiteral("percentage"), qRound(qBound(0.0, percent, 100.0) * 100.0) / 100.0);
    m_splitAllocations[index] = row;
    recomputeSplitValidation();
}

void CreatorUploadManager::updateCollaboratorRole(int index, const QString &role) {
    if (index < 0 || index >= m_splitAllocations.size())
        return;
    const QString r = role.trimmed().toLower();
    if (r != QStringLiteral("primary") && r != QStringLiteral("collaborator") && r != QStringLiteral("featured"))
        return;
    QVariantMap row = m_splitAllocations.at(index).toMap();
    row.insert(QStringLiteral("role"), r);
    m_splitAllocations[index] = row;
    recomputeSplitValidation();
}

void CreatorUploadManager::splitEvenly() {
    const int n = static_cast<int>(m_splitAllocations.size());
    if (n <= 0)
        return;
    const double each = std::floor((100.0 / static_cast<double>(n)) * 100.0) / 100.0;
    double assigned = 0.0;
    for (int i = 0; i < n; ++i) {
        QVariantMap row = m_splitAllocations.at(i).toMap();
        const double pct = (i == 0) ? (100.0 - each * static_cast<double>(n - 1)) : each;
        row.insert(QStringLiteral("percentage"), qRound(pct * 100.0) / 100.0);
        assigned += row.value(QStringLiteral("percentage")).toDouble();
        m_splitAllocations[i] = row;
    }
    Q_UNUSED(assigned);
    recomputeSplitValidation();
}

void CreatorUploadManager::loadShowrunners() {
    if (!m_backend || !m_backend->hasCreatorSession()) {
        m_sitesLoading = false;
        m_sitesError = tr("Verify your email first to load active Showrunners.");
        emit sitesChanged();
        return;
    }
    m_sitesLoading = true;
    m_sitesError.clear();
    emit sitesChanged();

    QPointer<CreatorUploadManager> self(this);
    m_backend->ensureSentinelAccessToken([self](bool ok, const QString &token, const QString &err) {
        if (!self || !self->m_backend)
            return;
        if (!ok) {
            self->m_sitesLoading = false;
            self->m_sitesError = err;
            emit self->sitesChanged();
            return;
        }
        const QUrl url(self->resolvedGatewayBase() + QStringLiteral("/api/sites"));
        QNetworkReply *reply = self->m_backend->networkManager()->get(makeGatewayRequest(url, token, 15000));
        connect(reply, &QNetworkReply::finished, self.data(), [self, reply] {
            reply->deleteLater();
            if (!self)
                return;
            self->m_sitesLoading = false;
            const int httpStatus = reply->attribute(QNetworkRequest::HttpStatusCodeAttribute).toInt();
            const QByteArray raw = reply->readAll();
            if (reply->error() != QNetworkReply::NoError || httpStatus < 200 || httpStatus >= 300) {
                self->m_sitesError = extractApiError(raw, httpStatus, tr("Unable to load Showrunners"));
                emit self->sitesChanged();
                return;
            }
            const QJsonObject root = QJsonDocument::fromJson(raw).object();
            const QJsonObject data = root.value(QStringLiteral("data")).toObject();
            const QJsonArray arr = data.value(QStringLiteral("sites")).toArray();

            QSet<QString> prevSelected;
            for (const QVariant &v : self->m_showrunnerSites) {
                if (v.toMap().value(QStringLiteral("selected")).toBool())
                    prevSelected.insert(v.toMap().value(QStringLiteral("siteDid")).toString());
            }

            self->m_showrunnerSites = parseAndOrderShowrunnerSites(
                arr, prevSelected, !self->m_hasAppliedDefaultSiteSelection);
            if (!self->m_showrunnerSites.isEmpty())
                self->m_hasAppliedDefaultSiteSelection = true;
            self->m_sitesError.clear();
            emit self->sitesChanged();
        });
    });
}

void CreatorUploadManager::toggleShowrunnerSite(const QString &siteDid) {
    m_hasAppliedDefaultSiteSelection = true;
    for (int i = 0; i < m_showrunnerSites.size(); ++i) {
        QVariantMap row = m_showrunnerSites.at(i).toMap();
        if (row.value(QStringLiteral("siteDid")).toString() == siteDid) {
            row.insert(QStringLiteral("selected"), !row.value(QStringLiteral("selected")).toBool());
            m_showrunnerSites[i] = row;
            emit sitesChanged();
            return;
        }
    }
}

void CreatorUploadManager::selectAllShowrunners(bool selected) {
    m_hasAppliedDefaultSiteSelection = true;
    for (int i = 0; i < m_showrunnerSites.size(); ++i) {
        QVariantMap row = m_showrunnerSites.at(i).toMap();
        row.insert(QStringLiteral("selected"), selected);
        m_showrunnerSites[i] = row;
    }
    emit sitesChanged();
}

void CreatorUploadManager::searchCreators(const QString &query) {
    const QString q = query.trimmed();
    if (q.size() < 2 || !m_backend || !m_backend->hasCreatorSession()) {
        m_creatorSearchResults.clear();
        m_searchingCreators = false;
        emit searchChanged();
        return;
    }
    m_searchingCreators = true;
    emit searchChanged();

    QPointer<CreatorUploadManager> self(this);
    m_backend->ensureSentinelAccessToken([self, q](bool ok, const QString &token, const QString &) {
        if (!self || !self->m_backend)
            return;
        if (!ok) {
            self->m_searchingCreators = false;
            emit self->searchChanged();
            return;
        }
        QUrl url(self->resolvedGatewayBase() + QStringLiteral("/api/creators/search"));
        QUrlQuery qs;
        qs.addQueryItem(QStringLiteral("q"), q);
        qs.addQueryItem(QStringLiteral("limit"), QStringLiteral("8"));
        url.setQuery(qs);

        QNetworkReply *reply = self->m_backend->networkManager()->get(makeGatewayRequest(url, token, 10000));
        connect(reply, &QNetworkReply::finished, self.data(), [self, reply] {
            reply->deleteLater();
            if (!self)
                return;
            self->m_searchingCreators = false;
            self->m_creatorSearchResults.clear();
            const int httpStatus = reply->attribute(QNetworkRequest::HttpStatusCodeAttribute).toInt();
            if (reply->error() == QNetworkReply::NoError && httpStatus >= 200 && httpStatus < 300) {
                const QJsonArray arr = QJsonDocument::fromJson(reply->readAll()).object().value(QStringLiteral("data")).toArray();
                for (const QJsonValue &v : arr) {
                    const QJsonObject o = v.toObject();
                    const QString email = o.value(QStringLiteral("email")).toString().trimmed().toLower();
                    if (email.isEmpty())
                        continue;
                    self->m_creatorSearchResults.append(QVariantMap{
                        {QStringLiteral("name"), o.value(QStringLiteral("name")).toString().trimmed()},
                        {QStringLiteral("email"), email},
                        {QStringLiteral("did"), o.value(QStringLiteral("did")).toString().trimmed()},
                    });
                }
            }
            emit self->searchChanged();
        });
    });
}

void CreatorUploadManager::clearCreatorSearch() {
    m_creatorSearchResults.clear();
    m_searchingCreators = false;
    emit searchChanged();
}

void CreatorUploadManager::selectVideoFile(const QString &localPathOrUrl) {
    QString path = localPathOrUrl.trimmed();
    if (path.startsWith(QStringLiteral("file://")))
        path = QUrl(path).toLocalFile();
    const QFileInfo fi(path);
    if (!fi.exists() || !fi.isFile()) {
        setPhaseState(QStringLiteral("error"), {}, false, tr("Selected video file does not exist."));
        return;
    }
    const QString mime = detectMimeType(path);
    if (mime.isEmpty()) {
        setPhaseState(QStringLiteral("error"), {}, false,
                      tr("Unsupported video format — choose MP4, MOV, M4V, WebM, AVI, or MKV."));
        return;
    }

    const int gen = ++m_opGen;
    m_filePath = fi.absoluteFilePath();
    m_fileName = fi.fileName();
    m_fileSize = fi.size();
    m_mimeType = mime;
    m_fileHash.clear();
    m_durationSeconds = 0.0;
    m_videoWidth = 0;
    m_videoHeight = 0;
    m_posterDataUrl.clear();
    m_duplicateDetected = false;
    m_duplicateContentDid.clear();
    m_duplicateStorageKey.clear();
    emit fileChanged();

    setPhaseState(QStringLiteral("hashing"), tr("Analyzing video & computing SHA-256 fingerprint..."), true);

    // Run whole-file OpenSSL SHA-256 + ffprobe/ffmpeg poster frame off the UI thread.
    const QString canonicalPath = fi.canonicalFilePath().isEmpty() ? m_filePath : fi.canonicalFilePath();
    auto lifecycle = m_lifecycle;
    QThread *worker = QThread::create([lifecycle, canonicalPath, gen] {
        if (lifecycle->destroyed.load(std::memory_order_acquire))
            return;
        const QString hash = computeFileSha256Hex(canonicalPath);
        if (lifecycle->destroyed.load(std::memory_order_acquire))
            return;
        const VideoProbeResult probe = probeVideoAndPoster(canonicalPath, &lifecycle->destroyed);
        std::lock_guard<std::mutex> lock(lifecycle->mutex);
        if (lifecycle->destroyed.load(std::memory_order_acquire) || !lifecycle->owner)
            return;
        CreatorUploadManager *target = lifecycle->owner;
        QMetaObject::invokeMethod(target, [target, gen, hash, probe] {
            if (gen != target->m_opGen)
                return;
            if (hash.isEmpty()) {
                target->setPhaseState(QStringLiteral("error"), {}, false, tr("Could not read or hash video file."));
                return;
            }
            target->m_fileHash = hash;
            target->m_durationSeconds = probe.durationSec;
            target->m_videoWidth = probe.width;
            target->m_videoHeight = probe.height;
            target->m_posterDataUrl = probe.posterDataUrl;
            emit target->fileChanged();
            target->checkDuplicateOnGateway();
        }, Qt::QueuedConnection);
    });
    m_probeThread = worker;
    connect(worker, &QThread::finished, worker, &QObject::deleteLater);
    worker->start();
}

void CreatorUploadManager::checkDuplicateOnGateway() {
    if (!m_backend || !m_backend->hasCreatorSession()) {
        setPhaseState(QStringLiteral("idle"), tr("Video ready — verify your email to upload."), false);
        return;
    }
    const int gen = m_opGen;
    setPhaseState(QStringLiteral("checking_duplicate"), tr("Checking your OCME library for duplicates..."), true);

    QPointer<CreatorUploadManager> self(this);
    m_backend->ensureSentinelAccessToken([self, gen](bool ok, const QString &token, const QString &err) {
        if (!self || gen != self->m_opGen)
            return;
        if (!ok) {
            self->setPhaseState(QStringLiteral("error"), {}, false, err);
            return;
        }
        const QUrl url(self->resolvedGatewayBase() + QStringLiteral("/api/upload/check-duplicate"));
        QJsonObject payload;
        payload.insert(QStringLiteral("fileHash"), self->m_fileHash);
        payload.insert(QStringLiteral("fileName"), self->m_fileName);
        payload.insert(QStringLiteral("fileSize"), static_cast<double>(self->m_fileSize));
        QJsonObject idCtx;
        idCtx.insert(QStringLiteral("surfaceClass"), QStringLiteral("personal_upload"));
        payload.insert(QStringLiteral("identityContext"), idCtx);

        QNetworkReply *reply = self->m_backend->networkManager()->post(
            makeGatewayRequest(url, token, 15000), QJsonDocument(payload).toJson(QJsonDocument::Compact));
        QObject::connect(reply, &QNetworkReply::finished, reply, &QObject::deleteLater);
        self->m_activeReply = reply;
        connect(reply, &QNetworkReply::finished, self.data(), [self, reply, gen] {
            if (!self || gen != self->m_opGen)
                return;
            const int httpStatus = reply->attribute(QNetworkRequest::HttpStatusCodeAttribute).toInt();
            const QByteArray raw = reply->readAll();
            if (reply->error() == QNetworkReply::NoError && httpStatus >= 200 && httpStatus < 300) {
                const QJsonObject data = QJsonDocument::fromJson(raw).object().value(QStringLiteral("data")).toObject();
                self->m_duplicateDetected = data.value(QStringLiteral("isDuplicate")).toBool(false);
                self->m_duplicateContentDid = data.value(QStringLiteral("existingContentDid")).toString().trimmed();
                self->m_duplicateStorageKey = data.value(QStringLiteral("existingStorageKey")).toString().trimmed();
                emit self->fileChanged();
                if (self->m_duplicateDetected && !self->m_duplicateContentDid.isEmpty()) {
                    self->setPhaseState(QStringLiteral("idle"),
                                        tr("Already in your OCME collection — ready to share directly with Showrunners!"),
                                        false);
                    return;
                }
            }
            self->setPhaseState(QStringLiteral("idle"), tr("Video verified & ready to upload."), false);
        });
    });
}

void CreatorUploadManager::startUploadAndPublish(const QString &title, const QString &description,
                                                 const QString &genre, const QString &keywordsCsv,
                                                 bool shareWithShowrunners) {
    if (m_busy)
        return;
    if (!m_backend || !m_backend->hasCreatorSession()) {
        setPhaseState(QStringLiteral("error"), {}, false, tr("Verify your email in Omarchy Rocks to upload videos."));
        return;
    }
    if (m_filePath.isEmpty() || m_fileHash.isEmpty()) {
        setPhaseState(QStringLiteral("error"), {}, false, tr("Choose a video file first."));
        return;
    }
    if (title.trimmed().isEmpty()) {
        setPhaseState(QStringLiteral("error"), {}, false, tr("Enter a video title before uploading."));
        return;
    }
    if (m_durationSeconds <= 0.0) {
        setPhaseState(QStringLiteral("error"), {}, false,
                      tr("Could not read video duration (install ffprobe or choose a standard MP4/MOV/WebM)."));
        return;
    }
    recomputeSplitValidation();
    if (!m_splitValid) {
        setPhaseState(QStringLiteral("error"), {}, false, m_splitError);
        return;
    }
    if (shareWithShowrunners && selectedShowrunnerCount() <= 0) {
        setPhaseState(QStringLiteral("error"), {}, false,
                      tr("Select at least one Showrunner, or choose Personal Collection Only."));
        return;
    }

    const int gen = ++m_opGen;
    m_pendingTitle = title.trimmed();
    m_pendingDescription = description.trimmed();
    m_pendingGenre = genre.trimmed().isEmpty() ? QStringLiteral("music_video") : genre.trimmed();
    m_pendingKeywords = parseKeywordsCsv(keywordsCsv);
    m_pendingShareWithShowrunners = shareWithShowrunners;
    m_publishedContentDid.clear();
    m_publishedMediaDid.clear();
    m_publishedSplitSheetDid.clear();
    m_publishedStatus.clear();
    m_pendingInvites = 0;
    m_invitationsSent = 0;
    m_invitationWarning.clear();
    m_sharedShowrunnerResults.clear();
    emit publishResultChanged();

    // Duplicate fast-path: already published canonically -> share straight to Showrunners without re-uploading!
    if (m_duplicateDetected && !m_duplicateContentDid.isEmpty() && m_pendingShareWithShowrunners) {
        m_publishedContentDid = m_duplicateContentDid;
        m_publishedStatus = QStringLiteral("active");
        emit publishResultChanged();
        m_progress = 0.85;
        emit progressChanged();
        shareWithSelectedShowrunners(m_duplicateContentDid);
        return;
    }

    m_progress = 0.02;
    m_uploadSpeedMbps = 0.0;
    m_completedChunks = 0;
    m_totalChunks = 0;
    m_bytesSentTotal = 0;
    m_uploadStartMs = QDateTime::currentMSecsSinceEpoch();
    emit progressChanged();

    setPhaseState(QStringLiteral("initializing"), tr("Preparing direct-to-R2 upload session..."), true);

    QPointer<CreatorUploadManager> self(this);
    m_backend->ensureSentinelAccessToken([self, gen](bool ok, const QString &token, const QString &err) {
        if (!self || gen != self->m_opGen)
            return;
        if (!ok) {
            self->setPhaseState(QStringLiteral("error"), {}, false, err);
            return;
        }
        self->beginMultipartInit(token);
    });
}

void CreatorUploadManager::beginMultipartInit(const QString &accessToken) {
    const int gen = m_opGen;
    const QUrl url(resolvedGatewayBase() + QStringLiteral("/api/upload/init"));
    QJsonObject payload;
    payload.insert(QStringLiteral("filename"), m_fileName);
    payload.insert(QStringLiteral("mimeType"), m_mimeType);
    payload.insert(QStringLiteral("fileSize"), static_cast<double>(m_fileSize));
    payload.insert(QStringLiteral("fileHash"), m_fileHash);
    payload.insert(QStringLiteral("clientProfile"), QStringLiteral("desktop"));

    QNetworkReply *reply = m_backend->networkManager()->post(
        makeGatewayRequest(url, accessToken, 20000), QJsonDocument(payload).toJson(QJsonDocument::Compact));
    m_activeReply = reply;
    connect(reply, &QNetworkReply::finished, this, [this, reply, gen] {
        reply->deleteLater();
        if (gen != m_opGen)
            return;
        const int httpStatus = reply->attribute(QNetworkRequest::HttpStatusCodeAttribute).toInt();
        const QByteArray raw = reply->readAll();
        if (reply->error() != QNetworkReply::NoError || httpStatus < 200 || httpStatus >= 300) {
            setPhaseState(QStringLiteral("error"), {}, false,
                          extractApiError(raw, httpStatus, tr("Failed to initialize upload")));
            return;
        }
        const QJsonObject data = QJsonDocument::fromJson(raw).object().value(QStringLiteral("data")).toObject();
        m_uploadId = data.value(QStringLiteral("uploadId")).toString().trimmed();
        m_storageKey = data.value(QStringLiteral("storageKey")).toString().trimmed();
        m_chunkSize = static_cast<qint64>(data.value(QStringLiteral("chunkSize")).toDouble(0.0));
        m_totalChunks = data.value(QStringLiteral("totalChunks")).toInt(0);
        m_presignedUrls.clear();
        m_uploadedParts.clear();
        m_remainingChunkIndices.clear();

        if (m_uploadId == QStringLiteral("existing")) {
            // Bytes already stored in R2 for this creator — skip straight to finalize!
            m_progress = 0.72;
            emit progressChanged();
            finalizeMultipartUpload();
            return;
        }

        if (m_chunkSize < 64 * 1024 || m_chunkSize > 128LL * 1024 * 1024
            || m_totalChunks <= 0 || m_totalChunks > 10000) {
            setPhaseState(QStringLiteral("error"), {}, false, tr("Upload server returned invalid chunk parameters."));
            return;
        }

        for (const QJsonValue &u : data.value(QStringLiteral("presignedUrls")).toArray())
            m_presignedUrls.append(u.toString());

        QSet<int> doneParts;
        for (const QJsonValue &cp : data.value(QStringLiteral("completedParts")).toArray()) {
            const QJsonObject o = cp.toObject();
            const int pn = o.value(QStringLiteral("partNumber")).toInt(0);
            const QString etag = normalizeEtag(o.value(QStringLiteral("etag")).toString().toLatin1());
            if (pn > 0 && !etag.isEmpty()) {
                doneParts.insert(pn);
                m_uploadedParts.append(PendingPart{pn, etag});
            }
        }

        for (int i = 0; i < m_totalChunks && i < m_presignedUrls.size(); ++i) {
            if (!doneParts.contains(i + 1))
                m_remainingChunkIndices.append(i);
        }
        m_completedChunks = doneParts.size();
        emit progressChanged();

        setPhaseState(QStringLiteral("uploading"),
                      tr("Uploading chunk %1 of %2...").arg(m_completedChunks + 1).arg(qMax(1, m_totalChunks)),
                      true);
        uploadNextChunk();
    });
}

void CreatorUploadManager::uploadNextChunk() {
    const int gen = m_opGen;
    if (m_remainingChunkIndices.isEmpty()) {
        std::sort(m_uploadedParts.begin(), m_uploadedParts.end(),
                  [](const PendingPart &a, const PendingPart &b) { return a.partNumber < b.partNumber; });
        finalizeMultipartUpload();
        return;
    }

    const int idx = m_remainingChunkIndices.takeFirst();
    const int partNumber = idx + 1;
    const QString presigned = m_presignedUrls.at(idx);
    const QUrl presignedUrl(presigned);
    const QString pScheme = presignedUrl.scheme().toLower();
    const QString pHost = presignedUrl.host().toLower();
    if (!presignedUrl.isValid()
        || !(pScheme == QStringLiteral("https")
             || (pScheme == QStringLiteral("http")
                 && (pHost == QStringLiteral("127.0.0.1") || pHost == QStringLiteral("localhost"))))) {
        setPhaseState(QStringLiteral("error"), {}, false, tr("Refused insecure upload URL from server."));
        return;
    }

    QFile f(m_filePath);
    if (!f.open(QIODevice::ReadOnly) || !f.seek(static_cast<qint64>(idx) * m_chunkSize)) {
        setPhaseState(QStringLiteral("error"), {}, false, tr("Could not read chunk %1 from disk.").arg(partNumber));
        return;
    }
    const QByteArray chunk = f.read(m_chunkSize);
    f.close();

    // CRITICAL: Direct R2 presigned PUT MUST NOT include an Authorization header!
    QNetworkRequest req{presignedUrl};
    req.setAttribute(QNetworkRequest::RedirectPolicyAttribute, QNetworkRequest::ManualRedirectPolicy);
    req.setHeader(QNetworkRequest::ContentTypeHeader, QStringLiteral("application/octet-stream"));
    req.setHeader(QNetworkRequest::ContentLengthHeader, chunk.size());
    req.setTransferTimeout(120000);

    QNetworkReply *reply = m_backend->networkManager()->put(req, chunk);
    m_activeReply = reply;
    const qint64 chunkLen = chunk.size();

    connect(reply, &QNetworkReply::uploadProgress, this, [this, gen](qint64 sent, qint64) {
        if (gen != m_opGen || m_fileSize <= 0)
            return;
        const qint64 totalSent = m_bytesSentTotal + sent;
        m_progress = qBound(0.05, 0.05 + 0.67 * (static_cast<double>(totalSent) / static_cast<double>(m_fileSize)), 0.72);
        const qint64 elapsedMs = qMax<qint64>(100, QDateTime::currentMSecsSinceEpoch() - m_uploadStartMs);
        m_uploadSpeedMbps = (static_cast<double>(totalSent) / (1024.0 * 1024.0)) / (static_cast<double>(elapsedMs) / 1000.0);
        emit progressChanged();
    });

    connect(reply, &QNetworkReply::finished, this, [this, reply, gen, partNumber, chunkLen] {
        reply->deleteLater();
        if (gen != m_opGen)
            return;
        const int httpStatus = reply->attribute(QNetworkRequest::HttpStatusCodeAttribute).toInt();
        if (reply->error() != QNetworkReply::NoError || httpStatus < 200 || httpStatus >= 300) {
            setPhaseState(QStringLiteral("error"), {}, false,
                          tr("Chunk %1 upload failed (HTTP %2).").arg(partNumber).arg(httpStatus));
            return;
        }
        const QString etag = normalizeEtag(reply->rawHeader("ETag"));
        if (etag.isEmpty()) {
            setPhaseState(QStringLiteral("error"), {}, false,
                          tr("Storage did not return an ETag for chunk %1.").arg(partNumber));
            return;
        }
        m_uploadedParts.append(PendingPart{partNumber, etag});
        m_bytesSentTotal += chunkLen;
        ++m_completedChunks;
        m_progress = qBound(0.05, 0.05 + 0.67 * (static_cast<double>(m_completedChunks) / static_cast<double>(qMax(1, m_totalChunks))), 0.72);
        emit progressChanged();
        setPhaseState(QStringLiteral("uploading"),
                      tr("Uploaded %1 / %2 chunks...").arg(m_completedChunks).arg(qMax(1, m_totalChunks)),
                      true);
        uploadNextChunk();
    });
}

void CreatorUploadManager::finalizeMultipartUpload() {
    const int gen = m_opGen;
    setPhaseState(QStringLiteral("finalizing"), tr("Verifying SHA-256 & assembling video in OCME storage..."), true);

    QPointer<CreatorUploadManager> self(this);
    m_backend->ensureSentinelAccessToken([self, gen](bool ok, const QString &token, const QString &err) {
        if (!self || !self->m_backend || gen != self->m_opGen)
            return;
        if (!ok) {
            self->setPhaseState(QStringLiteral("error"), {}, false, err);
            return;
        }
        const QUrl url(self->resolvedGatewayBase() + QStringLiteral("/api/upload/finalize"));
        QJsonArray partsArr;
        if (self->m_uploadId != QStringLiteral("existing")) {
            for (const PendingPart &p : self->m_uploadedParts) {
                QJsonObject po;
                po.insert(QStringLiteral("partNumber"), p.partNumber);
                po.insert(QStringLiteral("etag"), p.etag);
                partsArr.append(po);
            }
        }
        QJsonObject meta;
        meta.insert(QStringLiteral("title"), self->m_pendingTitle);
        if (!self->m_pendingDescription.isEmpty())
            meta.insert(QStringLiteral("description"), self->m_pendingDescription);
        meta.insert(QStringLiteral("filename"), self->m_fileName);
        meta.insert(QStringLiteral("mimeType"), self->m_mimeType);
        meta.insert(QStringLiteral("fileSize"), static_cast<double>(self->m_fileSize));
        meta.insert(QStringLiteral("fileHash"), self->m_fileHash);
        meta.insert(QStringLiteral("durationSeconds"), self->m_durationSeconds);
        if (self->m_videoWidth > 0) meta.insert(QStringLiteral("width"), self->m_videoWidth);
        if (self->m_videoHeight > 0) meta.insert(QStringLiteral("height"), self->m_videoHeight);
        if (!self->m_posterDataUrl.isEmpty()) meta.insert(QStringLiteral("thumbnailBase64"), self->m_posterDataUrl);

        QJsonObject payload;
        payload.insert(QStringLiteral("uploadId"), self->m_uploadId);
        payload.insert(QStringLiteral("storageKey"), self->m_storageKey);
        payload.insert(QStringLiteral("parts"), partsArr);
        payload.insert(QStringLiteral("metadata"), meta);

        QNetworkReply *reply = self->m_backend->networkManager()->post(
            makeGatewayRequest(url, token, 60000), QJsonDocument(payload).toJson(QJsonDocument::Compact));
        self->m_activeReply = reply;
        connect(reply, &QNetworkReply::finished, self.data(), [self, reply, gen] {
            reply->deleteLater();
            if (!self || gen != self->m_opGen)
                return;
            const int httpStatus = reply->attribute(QNetworkRequest::HttpStatusCodeAttribute).toInt();
            const QByteArray raw = reply->readAll();
            if (reply->error() != QNetworkReply::NoError || (httpStatus != 200 && httpStatus != 202)) {
                self->setPhaseState(QStringLiteral("error"), {}, false,
                                    extractApiError(raw, httpStatus, tr("Failed to finalize upload")));
                return;
            }
            const QJsonObject data = QJsonDocument::fromJson(raw).object().value(QStringLiteral("data")).toObject();
            if (httpStatus == 202 || data.value(QStringLiteral("status")).toString() == QStringLiteral("accepted")) {
                self->m_asyncFinalizeJobId = data.value(QStringLiteral("jobId")).toString().trimmed();
                self->setPhaseState(QStringLiteral("finalizing"), tr("Finalizing large video in background..."), true);
                self->m_finalizePollTimer.start();
                return;
            }
            const QString draftDid = data.value(QStringLiteral("contentDid")).toString().trimmed();
            if (draftDid.isEmpty()) {
                self->setPhaseState(QStringLiteral("error"), {}, false, tr("Finalize succeeded without a content ID."));
                return;
            }
            self->m_progress = 0.80;
            emit self->progressChanged();
            self->publishDraftContent(draftDid);
        });
    });
}

void CreatorUploadManager::pollAsyncFinalizeJob() {
    if (m_asyncFinalizeJobId.isEmpty() || !m_backend) {
        m_finalizePollTimer.stop();
        return;
    }
    if (m_finalizePollInFlight)
        return;
    m_finalizePollInFlight = true;
    const int gen = m_opGen;
    QPointer<CreatorUploadManager> self(this);
    m_backend->ensureSentinelAccessToken([self, gen](bool ok, const QString &token, const QString &err) {
        if (!self)
            return;
        if (gen != self->m_opGen) {
            self->m_finalizePollInFlight = false;
            return;
        }
        if (!ok) {
            self->m_finalizePollInFlight = false;
            self->m_finalizePollTimer.stop();
            self->setPhaseState(QStringLiteral("error"), {}, false, err);
            return;
        }
        QUrl url(self->resolvedGatewayBase() + QStringLiteral("/api/upload/finalize/status"));
        QUrlQuery qs;
        qs.addQueryItem(QStringLiteral("jobId"), self->m_asyncFinalizeJobId);
        url.setQuery(qs);

        QNetworkReply *reply = self->m_backend->networkManager()->get(makeGatewayRequest(url, token, 15000));
        self->m_finalizePollReply = reply;
        QObject::connect(reply, &QNetworkReply::finished, reply, &QObject::deleteLater);
        connect(reply, &QNetworkReply::finished, self.data(), [self, reply, gen] {
            if (!self)
                return;
            self->m_finalizePollInFlight = false;
            if (gen != self->m_opGen)
                return;
            const QJsonObject data = QJsonDocument::fromJson(reply->readAll()).object().value(QStringLiteral("data")).toObject();
            const QString st = data.value(QStringLiteral("status")).toString().toLower();
            if (st == QStringLiteral("completed")) {
                self->m_finalizePollTimer.stop();
                self->m_asyncFinalizeJobId.clear();
                const QString draftDid = data.value(QStringLiteral("contentDid")).toString().trimmed();
                self->m_progress = 0.80;
                emit self->progressChanged();
                self->publishDraftContent(draftDid);
            } else if (st == QStringLiteral("failed")) {
                self->m_finalizePollTimer.stop();
                self->m_asyncFinalizeJobId.clear();
                self->setPhaseState(QStringLiteral("error"), {}, false,
                                    data.value(QStringLiteral("error")).toString(tr("Background finalization failed.")));
            }
        });
    });
}

void CreatorUploadManager::publishDraftContent(const QString &draftDid) {
    const int gen = m_opGen;
    setPhaseState(QStringLiteral("publishing"), tr("Minting OCME Content DID & Split Sheet..."), true);

    QPointer<CreatorUploadManager> self(this);
    m_backend->ensureSentinelAccessToken([self, gen, draftDid](bool ok, const QString &token, const QString &err) {
        if (!self || !self->m_backend || gen != self->m_opGen)
            return;
        if (!ok) {
            self->setPhaseState(QStringLiteral("error"), {}, false, err);
            return;
        }
        const QUrl url(self->resolvedGatewayBase() + QStringLiteral("/api/content/")
                       + QString::fromUtf8(QUrl::toPercentEncoding(draftDid)) + QStringLiteral("/publish"));
        const QJsonObject payload = buildPublishPayload(
            self->m_pendingTitle, self->m_pendingDescription, self->m_pendingGenre, self->m_pendingKeywords,
            self->m_splitAllocations);

        QNetworkReply *reply = self->m_backend->networkManager()->post(
            makeGatewayRequest(url, token, 30000), QJsonDocument(payload).toJson(QJsonDocument::Compact));
        self->m_activeReply = reply;
        connect(reply, &QNetworkReply::finished, self.data(), [self, reply, gen] {
            reply->deleteLater();
            if (!self || gen != self->m_opGen)
                return;
            const int httpStatus = reply->attribute(QNetworkRequest::HttpStatusCodeAttribute).toInt();
            const QByteArray raw = reply->readAll();
            if (reply->error() != QNetworkReply::NoError || httpStatus < 200 || httpStatus >= 300) {
                self->setPhaseState(QStringLiteral("error"), {}, false,
                                    extractApiError(raw, httpStatus, tr("Failed to publish content & split sheet")));
                return;
            }
            const QJsonObject data = QJsonDocument::fromJson(raw).object().value(QStringLiteral("data")).toObject();
            self->m_publishedContentDid = data.value(QStringLiteral("contentDid")).toString().trimmed();
            self->m_publishedMediaDid = data.value(QStringLiteral("mediaDid")).toString().trimmed();
            self->m_publishedSplitSheetDid = data.value(QStringLiteral("splitSheetDid")).toString().trimmed();
            self->m_publishedStatus = data.value(QStringLiteral("status")).toString(QStringLiteral("active"));
            self->m_pendingInvites = data.value(QStringLiteral("pendingInvites")).toInt(0);
            self->m_invitationsSent = data.value(QStringLiteral("invitationsSent")).toInt(0);
            self->m_invitationWarning = data.value(QStringLiteral("invitationWarning")).toString().trimmed();
            emit self->publishResultChanged();

            if (self->m_pendingShareWithShowrunners && self->selectedShowrunnerCount() > 0 && !self->m_publishedContentDid.isEmpty()) {
                self->m_progress = 0.90;
                emit self->progressChanged();
                self->shareWithSelectedShowrunners(self->m_publishedContentDid);
                return;
            }

            self->m_progress = 1.0;
            emit self->progressChanged();
            self->setPhaseState(QStringLiteral("done"), tr("Saved to your OCME Personal Video Collection!"), false);
            emit self->uploadSucceeded(self->m_publishedContentDid);
            if (self->m_backend)
                self->m_backend->showToast(tr("Video published to your OCME collection!"), QStringLiteral("success"));
        });
    });
}

void CreatorUploadManager::shareWithSelectedShowrunners(const QString &canonicalDid) {
    m_targetSitesQueue.clear();
    m_cumulativePublishedSites.clear();
    m_sharedShowrunnerResults.clear();
    for (const QVariant &v : m_showrunnerSites) {
        const QVariantMap row = v.toMap();
        if (row.value(QStringLiteral("selected")).toBool())
            m_targetSitesQueue.append(row);
    }
    if (m_targetSitesQueue.isEmpty()) {
        m_progress = 1.0;
        emit progressChanged();
        setPhaseState(QStringLiteral("done"), tr("Video published to your OCME collection!"), false);
        emit uploadSucceeded(canonicalDid);
        return;
    }
    publishNextShowrunnerTarget(canonicalDid, 0);
}

void CreatorUploadManager::publishNextShowrunnerTarget(const QString &canonicalDid, int idx) {
    const int gen = m_opGen;
    if (idx >= m_targetSitesQueue.size()) {
        m_progress = 1.0;
        emit progressChanged();
        setPhaseState(QStringLiteral("done"),
                      tr("Published & shared with %Ln Showrunners!", "", static_cast<int>(m_sharedShowrunnerResults.size())),
                      false);
        emit uploadSucceeded(canonicalDid);
        if (m_backend)
            m_backend->showToast(tr("Video published & shared with Showrunners!"), QStringLiteral("success"));
        return;
    }

    const QVariantMap site = m_targetSitesQueue.at(idx).toMap();
    const QString siteDid = site.value(QStringLiteral("siteDid")).toString();
    const QString srDid = site.value(QStringLiteral("showrunnerDid")).toString();
    const QString srSlug = site.value(QStringLiteral("showrunnerSlug")).toString();
    const QString name = site.value(QStringLiteral("name")).toString();
    setPhaseState(QStringLiteral("sharing"),
                  tr("Sharing with %1 (%2/%3)...").arg(name).arg(idx + 1).arg(m_targetSitesQueue.size()),
                  true);

    QPointer<CreatorUploadManager> self(this);
    m_backend->ensureSentinelAccessToken([self, gen, canonicalDid, idx, siteDid, srDid, srSlug, name](
                                             bool ok, const QString &token, const QString &err) {
        if (!self || !self->m_backend || gen != self->m_opGen)
            return;
        if (!ok) {
            self->setPhaseState(QStringLiteral("error"), {}, false, err);
            return;
        }
        QStringList cumulative = self->m_cumulativePublishedSites;
        cumulative.append(siteDid);
        const QUrl url(self->resolvedGatewayBase() + QStringLiteral("/api/content/")
                       + QString::fromUtf8(QUrl::toPercentEncoding(canonicalDid)) + QStringLiteral("/publish-target"));
        const QJsonObject payload = buildPublishTargetPayload(siteDid, srDid, srSlug, cumulative);

        QNetworkReply *reply = self->m_backend->networkManager()->post(
            makeGatewayRequest(url, token, 25000), QJsonDocument(payload).toJson(QJsonDocument::Compact));
        self->m_activeReply = reply;
        connect(reply, &QNetworkReply::finished, self.data(), [self, reply, gen, canonicalDid, idx, siteDid, name] {
            reply->deleteLater();
            if (!self || gen != self->m_opGen)
                return;
            const int httpStatus = reply->attribute(QNetworkRequest::HttpStatusCodeAttribute).toInt();
            const QByteArray raw = reply->readAll();
            const bool okTarget = reply->error() == QNetworkReply::NoError && httpStatus >= 200 && httpStatus < 300;
            if (okTarget)
                self->m_cumulativePublishedSites.append(siteDid);
            self->m_sharedShowrunnerResults.append(QVariantMap{
                {QStringLiteral("siteDid"), siteDid},
                {QStringLiteral("name"), name},
                {QStringLiteral("ok"), okTarget},
                {QStringLiteral("error"), okTarget ? QString() : extractApiError(raw, httpStatus, tr("Share failed"))},
            });
            emit self->publishResultChanged();
            self->m_progress = 0.90 + 0.10 * (static_cast<double>(idx + 1) / static_cast<double>(self->m_targetSitesQueue.size()));
            emit self->progressChanged();
            self->publishNextShowrunnerTarget(canonicalDid, idx + 1);
        });
    });
}

void CreatorUploadManager::cancelUpload() {
    ++m_opGen;
    m_finalizePollTimer.stop();
    m_finalizePollInFlight = false;
    if (m_activeReply) {
        m_activeReply->abort();
        m_activeReply.clear();
    }
    if (m_finalizePollReply) {
        m_finalizePollReply->abort();
        m_finalizePollReply.clear();
    }
    // Cleanly abort any in-flight multipart R2 session so no orphan parts remain.
    if (!m_uploadId.isEmpty() && m_uploadId != QStringLiteral("existing") && !m_storageKey.isEmpty()
        && m_backend && m_backend->hasCreatorSession()) {
        const QString uploadId = m_uploadId;
        const QString storageKey = m_storageKey;
        QPointer<CreatorUploadManager> self(this);
        m_backend->ensureSentinelAccessToken([self, uploadId, storageKey](bool ok, const QString &token, const QString &) {
            if (!ok || !self || !self->m_backend)
                return;
            QJsonObject body;
            body.insert(QStringLiteral("uploadId"), uploadId);
            body.insert(QStringLiteral("storageKey"), storageKey);
            QNetworkReply *r = self->m_backend->networkManager()->post(
                makeGatewayRequest(QUrl(self->resolvedGatewayBase() + QStringLiteral("/api/upload/abort")), token, 10000),
                QJsonDocument(body).toJson(QJsonDocument::Compact));
            connect(r, &QNetworkReply::finished, r, &QObject::deleteLater);
        });
    }
    m_uploadId.clear();
    m_storageKey.clear();
    m_asyncFinalizeJobId.clear();
    m_progress = 0.0;
    m_uploadSpeedMbps = 0.0;
    emit progressChanged();
    setPhaseState(QStringLiteral("idle"), tr("Upload cancelled."), false);
}

void CreatorUploadManager::resendCollaboratorInvites() {
    if (m_publishedContentDid.isEmpty() || !m_backend || !m_backend->hasCreatorSession())
        return;
    const QString did = m_publishedContentDid;
    QPointer<CreatorUploadManager> self(this);
    m_backend->ensureSentinelAccessToken([self, did](bool ok, const QString &token, const QString &err) {
        if (!self || !self->m_backend)
            return;
        if (!ok) {
            self->m_backend->showToast(err, QStringLiteral("error"));
            return;
        }
        const QUrl url(self->resolvedGatewayBase() + QStringLiteral("/api/content/")
                       + QString::fromUtf8(QUrl::toPercentEncoding(did))
                       + QStringLiteral("/resend-collab-invites"));
        QNetworkReply *r = self->m_backend->networkManager()->post(makeGatewayRequest(url, token, 15000), QByteArray("{}"));
        connect(r, &QNetworkReply::finished, self.data(), [self, r] {
            r->deleteLater();
            if (!self)
                return;
            const int st = r->attribute(QNetworkRequest::HttpStatusCodeAttribute).toInt();
            if (r->error() == QNetworkReply::NoError && st >= 200 && st < 300) {
                self->m_invitationWarning.clear();
                emit self->publishResultChanged();
                if (self->m_backend) self->m_backend->showToast(tr("Collaborator invites resent"), QStringLiteral("success"));
            } else if (self->m_backend) {
                self->m_backend->showToast(tr("Could not resend collaborator invites"), QStringLiteral("error"));
            }
        });
    });
}

void CreatorUploadManager::reset() {
    cancelUpload();
    m_filePath.clear();
    m_fileName.clear();
    m_fileSize = 0;
    m_mimeType.clear();
    m_fileHash.clear();
    m_durationSeconds = 0.0;
    m_videoWidth = 0;
    m_videoHeight = 0;
    m_posterDataUrl.clear();
    m_duplicateDetected = false;
    m_duplicateContentDid.clear();
    m_duplicateStorageKey.clear();
    m_publishedContentDid.clear();
    m_publishedMediaDid.clear();
    m_publishedSplitSheetDid.clear();
    m_publishedStatus.clear();
    m_pendingInvites = 0;
    m_invitationsSent = 0;
    m_invitationWarning.clear();
    m_sharedShowrunnerResults.clear();
    m_errorText.clear();
    m_statusText.clear();
    m_phase = QStringLiteral("idle");
    resetSplitSheet();
    emit fileChanged();
    emit publishResultChanged();
    emit stateChanged();
}

void CreatorUploadManager::copyToClipboard(const QString &text, const QString &label) const {
    const QString cleaned = text.trimmed();
    if (cleaned.isEmpty())
        return;
    if (QClipboard *cb = QGuiApplication::clipboard())
        cb->setText(cleaned);
    if (m_backend) {
        const QString msg = label.isEmpty() ? tr("Copied to clipboard") : tr("Copied %1").arg(label);
        m_backend->showToast(msg, QStringLiteral("success"));
    }
}
