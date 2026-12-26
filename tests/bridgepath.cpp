// SPDX-FileCopyrightText: 2026 ProCam Contributors
// SPDX-License-Identifier: BSD-3-Clause
//
// The app's and the helper's side of the capture commands, against each other.
#include "../src/bridgepath.h"
#include "../sfos-camera2-bridge/android/preview_commands.h"
#undef NDEBUG
#include <cassert>
#include <cstdio>

#include <QStringList>

static preview_command command;

int main()
{
    // Plain names travel as they always did.
    const QString plain = QStringLiteral("/home/defaultuser/Pictures/ProCam/20261224_120000_001.warm.raw16");
    assert(BridgePath::encode(plain) == plain.toLatin1());
    assert(BridgePath::decode(plain) == plain);

    const QStringList folders = {
        QStringLiteral("/home/defaultuser/Pictures/ProCam"),
        QStringLiteral("/home/defaultuser/Pictures/Street Photos"),
        QString::fromUtf8("/home/defaultuser/Pictures/Fotky z l\xc3\xa9ta"),
        // "à" ends in the byte A0, a space to whoever reads it as Latin-1.
        QString::fromUtf8("/run/media/defaultuser/SD 64/voil\xc3\xa0 \xc3\x85"),
        QString::fromUtf8("/home/defaultuser/Pictures/\xd0\x9b\xd0\xb5\xd1\x82\xd0\xbe"),
        QStringLiteral("/home/defaultuser/Pictures/100% path=x \"a\" %20\tb"),
    };
    for (const QString &folder : folders) {
        const QString raw = folder + QStringLiteral("/a.raw16"), json = folder + QStringLiteral("/a.json");
        const QByteArray line = "capture-raw " + BridgePath::encode(raw) + ' ' + BridgePath::encode(json) + " flash";
        assert(preview_parse_capture_command(line.constData(), &command));
        assert(command.type == PREVIEW_COMMAND_CAPTURE_RAW && command.flash);
        assert(QFile::decodeName(command.path) == raw && QFile::decodeName(command.metadata_path) == json);
        // The answer: one word, which gives the same name back.
        char answer[3 * 4096 + 1];
        assert(preview_encode_path(command.metadata_path, answer, sizeof(answer)));
        const QString field = QString::fromLatin1(answer);
        assert(field.simplified() == field && !field.contains(QLatin1Char(' ')));
        assert(BridgePath::decode(field) == json);
    }

    // The largest night burst in a folder with a long Cyrillic name fits.
    const QString deep = QStringLiteral("/run/media/defaultuser/0123-4567/DCIM/")
            + QString(60, QChar(0x0416)) + QStringLiteral("/20261224_120000_001_frame");
    QByteArray burst = "capture-raw-burst 16 19200 1000000000";
    for (int i = 0; i < 16; ++i)
        burst += ' ' + BridgePath::encode(deep + QString::number(i) + QStringLiteral(".warm.raw16"))
                + ' ' + BridgePath::encode(deep + QString::number(i) + QStringLiteral(".warm.json"));
    burst += '\n';
    assert(burst.size() > 8192 && burst.size() <= BridgePath::MaxCommandBytes);
    assert(BridgePath::MaxCommandBytes == int(sizeof(preview_command_buffer::data)) - 1);
    assert(preview_parse_capture_command(burst.trimmed().constData(), &command));
    assert(command.type == PREVIEW_COMMAND_CAPTURE_RAW_BRACKET && command.bracket_count == 16);
    assert(QFile::decodeName(command.bracket_paths[15]) == deep + QStringLiteral("15.warm.raw16"));
    std::puts("Bridge path tests passed");
    return 0;
}
