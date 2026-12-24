// SPDX-License-Identifier: MIT
#pragma once

#include <QByteArray>
#include <QString>
#include <QStringList>

#include <optional>
#include <sys/stat.h>

namespace omarchy::bezz {

// Read-only lock inspection. A clear result never authorizes transport.
bool reviewBlocked();

struct Source {
    QString sha256;
    qint64 bytes = 0;
    qint64 durationMs = 0;
    QString mediaType;
};

struct Selection {
    QString target;
    qint64 inMs = 0;
    qint64 outMs = 0;
    QString screening = QStringLiteral("unreviewed");

    bool valid() const;
};

// Keep the source locator and the stat snapshot out of the wire builder.
struct LocalInput {
    QString root;
    QString relative;
    std::optional<QString> expectedSha256;
    // Optional local Rocks export. These fields never enter the proposal.
    QString playlistPath;
    QString itemId;
    std::optional<QString> expectedRevision;

    std::optional<Source> inspect(QString &error);
    bool unchanged() const;
    QString playlistRevision() const { return m_playlistRevision; }

private:
    struct stat m_snapshot {};
    QStringList m_inspectedInput;
    QString m_playlistRevision;
};

struct Proposal {
    QByteArray canonical;
    QString sha256;
    QString playlistId;
    QString targetAgent;
};

std::optional<Proposal> freeze(const Source &source, const Selection &selection, QString &error);

// Local, create-only snapshot. The file name is the SHA-256 of the canonical bytes.
bool savePrivate(const QString &directory, const Proposal &proposal, const LocalInput *inspected = nullptr);

struct NoteMatch {
    QString sha256;
    qint64 positionMs;
};

// A match describes a draft only. Never return untrusted text to the terminal.
std::optional<NoteMatch> checkNote(const QString &originalPath, const QByteArray &reply);

} // namespace omarchy::bezz
