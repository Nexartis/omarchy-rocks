// SPDX-License-Identifier: MIT
#include "playlist_review.h"

#include <omarchy_kit/crypto/playlist_handoff_wire.hpp>

#include <QCommandLineParser>
#include <QCoreApplication>
#include <QFile>
#include <QJsonDocument>
#include <QRegularExpression>
#include <QSet>
#include <QTextStream>

#include <termios.h>
#include <unistd.h>

namespace {

using namespace omarchy::bezz;

int fail(const QString &error) {
    QTextStream(stderr) << error << Qt::endl;
    return 1;
}

qint64 number(const QString &input) {
    static const QRegularExpression decimal(QStringLiteral("\\A[0-9]{1,16}\\z"));
    return decimal.match(input).hasMatch() ? input.toLongLong() : -1;
}

bool confirm(const QByteArray &word) {
    // Ignore queued input from before this decision was displayed.
    if (::tcflush(STDIN_FILENO, TCIFLUSH) != 0)
        return false;
    QTextStream(stderr) << "Type " << word << " to continue or press Enter to cancel. " << Qt::flush;
    QFile input;
    return input.open(stdin, QIODevice::ReadOnly | QIODevice::Unbuffered)
        && input.readLine(32) == word + '\n';
}

QString timestamp(qint64 ms) {
    const auto pad = QLatin1Char('0');
    return QStringLiteral("%1:%2:%3.%4").arg(ms / 3600000, 2, 10, pad)
        .arg(ms / 60000 % 60, 2, 10, pad).arg(ms / 1000 % 60, 2, 10, pad)
        .arg(ms % 1000, 3, 10, pad);
}

int review(const QCommandLineParser &options, const Selection &selection, LocalInput &input) {
    if (!::isatty(STDIN_FILENO) || !::isatty(STDERR_FILENO))
        return fail("Review requires a terminal. Use --dry-run for an unsaved preview.");
    QTextStream terminal(stderr);
    if (!input.playlistPath.isEmpty())
        terminal << "Check one local item against the selected Rocks playlist export.\n";
    terminal << "Bezz  /  Local review\n"
             << "Inspect one entire recording for duration, size, media type and SHA-256.\n"
             << "No playback, edits, network access or automatic delivery.\n" << Qt::flush;
    if (!confirm("INSPECT"))
        return fail("Cancelled before inspection.");

    terminal << "Checking the whole recording. Press Ctrl+C to stop.\n" << Qt::flush;
    QString error;
    const auto source = input.inspect(error);
    if (!source)
        return fail(error);
    const auto proposal = freeze(*source, selection, error);
    if (!proposal)
        return fail(error);

    if (!input.playlistRevision().isEmpty())
        terminal << "Playlist    " << input.playlistRevision() << '\n';
    terminal << "\nBezz  /  " << selection.target << "  /  " << proposal->targetAgent << '\n'
             << "Selected    " << timestamp(selection.inMs) << " to " << timestamp(selection.outMs)
             << "  (" << timestamp(selection.outMs - selection.inMs) << ")\n"
             << "Original    " << source->mediaType << "  " << timestamp(source->durationMs)
             << "  " << source->bytes << " bytes\n"
             << "Screening   " << selection.screening << "  /  Rights pending\n"
             << "Source      " << source->sha256 << '\n'
             << "Inventory   " << (input.expectedSha256 ? "Matched SHA-256" : "No expected digest supplied") << '\n'
             << "Revision    " << proposal->playlistId << '\n'
             << "Review      " << proposal->sha256 << ".json\n\n"
             << "Save a private review request with these details, IDs and timestamp.\n"
             << "No paths, filenames, media bytes, permissions or messages will be sent.\n"
             << Qt::flush;
    if (!confirm("SAVE"))
        return fail("Cancelled. No review saved.");
    if (reviewBlocked())
        return fail("Privacy Shield prevents local review.");
    if (!input.unchanged())
        return fail("Source or playlist changed. Inspect it again before saving.");
    if (!savePrivate(options.value("save-in"), *proposal, &input))
        return fail("Cannot create a new snapshot. Choose a private local folder with mode 0700.");
    terminal << "Saved locally. Nothing sent." << Qt::endl;
    return 0;
}

int inspectNote(const QString &originalPath) {
    constexpr auto limit = OmarchyKit::Crypto::kPlaylistHandoffMaxBytes;
    QFile input;
    if (::isatty(STDIN_FILENO) || !input.open(stdin, QIODevice::ReadOnly))
        return fail("Provide a Studio draft reply on standard input.");
    QByteArray bytes;
    while (bytes.size() <= limit) {
        const auto block = input.read(limit + 1 - bytes.size());
        if (block.isEmpty())
            break;
        bytes.append(block);
    }
    if (input.error() != QFileDevice::NoError || bytes.size() > limit)
        return fail("Cannot read a bounded Studio reply.");
    const auto match = checkNote(originalPath, bytes);
    if (!match || reviewBlocked())
        return fail("Cannot match the note to the current private selection.");
    const QJsonObject result{{"status", "unverified"}, {"executed", false},
                             {"sha256", match->sha256}, {"position_ms", match->positionMs}};
    const auto output = QJsonDocument(result).toJson(QJsonDocument::Compact);
    QFile receipt;
    if (!receipt.open(stdout, QIODevice::WriteOnly)
        || receipt.write(output) != output.size() || !receipt.flush())
        return fail("Cannot write the note check.");
    return 0;
}

} // namespace

int main(int argc, char **argv) {
    QCoreApplication app(argc, argv);
    QCommandLineParser parser;
    parser.setApplicationDescription(
        "Bezz local playlist review. No playback, agent session, upload or delivery.\n"
        "Use --review with --root, --file and --save-in to inspect and save privately.\n"
        "Use --dry-run with source metadata or --allow-inspect and a local file.\n"
        "Both modes require --target, --in-ms and --out-ms.");
    parser.addHelpOption();
    parser.addOptions({
        {"check-note", "Check a Studio note from stdin against an absolute original file.", "original"},
        {"review", "Confirm local inspection and saving in a terminal."},
        {"dry-run", "Write a fresh canonical v1 preview to stdout without saving."},
        {"target", "squircle or open-creator-studio.", "app"},
        {"in-ms", "Inclusive start in the original recording.", "ms"},
        {"out-ms", "Exclusive end in the original recording.", "ms"},
        {"screening", "unreviewed (default) or needs_fix.", "status", "unreviewed"},
        {"root", "Absolute approved local media folder.", "folder"},
        {"file", "Relative MP4, MOV, M4A or WAV file under --root.", "recording"},
        {"playlist", "Check the current Rocks v1 playlist export at this absolute path.", "bundle"},
        {"item-id", "Select a unique local item ID in --playlist.", "id"},
        {"expect-revision", "Require this exact SHA-256 of the playlist export.", "digest"},
        {"expect-sha256", "Local only. Reject a different recording than the inventory.", "digest"},
        {"allow-inspect", "Permit whole-file inspection for a local dry run."},
        {"save-in", "Existing private destination folder for --review.", "folder"},
        {"sha256", "Metadata only. Full original SHA-256 in lowercase hex.", "digest"},
        {"bytes", "Metadata only. Full original byte count.", "size"},
        {"duration-ms", "Metadata only. Full original duration in milliseconds.", "ms"},
        {"media-type", "Metadata only. video or audio.", "type"},
    });
    if (!parser.parse(app.arguments()) || !parser.positionalArguments().isEmpty())
        return fail("Invalid arguments. See --help for the supported options.");
    const auto names = parser.optionNames();
    if (QSet<QString>(names.cbegin(), names.cend()).size() != names.size())
        return fail("Specify each option only once.");
    if (parser.isSet("help") || parser.isSet("help-all"))
        parser.showHelp();
    if (reviewBlocked())
        return fail("Privacy Shield prevents local review.");
    if (parser.isSet("check-note")) {
        if (names.size() != 1)
            return fail("Use --check-note on its own.");
        return inspectNote(parser.value("check-note"));
    }
    const bool interactive = parser.isSet("review");
    if (interactive == parser.isSet("dry-run"))
        return fail("Choose exactly one of --review or --dry-run.");

    Selection selection{parser.value("target"), number(parser.value("in-ms")),
                        number(parser.value("out-ms")), parser.value("screening")};
    if (!selection.valid())
        return fail("Choose a supported target and screening status with 0 <= in-ms < out-ms.");

    const bool local = interactive || parser.isSet("allow-inspect");
    const bool hasMetadata = parser.isSet("bytes") || parser.isSet("sha256")
        || parser.isSet("duration-ms") || parser.isSet("media-type");
    if (interactive != parser.isSet("save-in") || (interactive && parser.isSet("allow-inspect"))
        || (!local && parser.isSet("expect-sha256"))
        || local != parser.isSet("root") || local != parser.isSet("file") || local == hasMetadata)
        return fail("Choose metadata only or explicit local inspection. See --help for the options.");

    const bool bound = parser.isSet("playlist") || parser.isSet("item-id") || parser.isSet("expect-revision");
    if (bound && (!local || parser.value("playlist").isEmpty() || parser.value("item-id").trimmed().isEmpty()))
        return fail("Use --playlist and --item-id with local inspection.");
    LocalInput input;
    input.playlistPath = parser.value("playlist");
    input.itemId = parser.value("item-id");
    if (parser.isSet("expect-revision"))
        input.expectedRevision = parser.value("expect-revision");
    input.root = parser.value("root");
    input.relative = parser.value("file");
    if (parser.isSet("expect-sha256"))
        input.expectedSha256 = parser.value("expect-sha256");
    if (interactive)
        return review(parser, selection, input);

    QString error;
    std::optional<Source> source;
    if (local) {
        source = input.inspect(error);
    } else {
        source = Source{parser.value("sha256"), number(parser.value("bytes")),
                        number(parser.value("duration-ms")), parser.value("media-type")};
    }
    if (!source)
        return fail(error);
    const auto proposal = freeze(*source, selection, error);
    if (!proposal)
        return fail(error);
    if (reviewBlocked())
        return fail("Privacy Shield prevents local review.");
    if (local && !input.unchanged())
        return fail("Source or playlist changed. Inspect it again before previewing.");
    QFile output;
    if (!output.open(stdout, QIODevice::WriteOnly)
        || output.write(proposal->canonical) != proposal->canonical.size() || !output.flush())
        return fail("Cannot write the review preview.");
    return 0;
}
