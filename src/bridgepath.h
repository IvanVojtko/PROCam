// SPDX-FileCopyrightText: 2026 ProCam Contributors
// SPDX-License-Identifier: BSD-3-Clause

#ifndef BRIDGEPATH_H
#define BRIDGEPATH_H

#include <QByteArray>
#include <QFile>
#include <QString>

// File names on their way to the Camera2 helper and back. Its commands and
// answers are lines of words separated by spaces, so a folder called "Street
// Photos" or "Fotky z léta" would come apart. Everything but plain letters,
// digits and "/-._~" travels as %XX; the helper does the same in its answers
// (preview_decode_path and preview_encode_path in preview_commands.h).
namespace BridgePath {

// The helper's command buffer (struct preview_command_buffer), less its end.
constexpr int MaxCommandBytes = 32768 - 1;

inline QByteArray encode(const QString &path)
{
    return QFile::encodeName(path).toPercentEncoding(QByteArrayLiteral("/"));
}

// `field` as it stood in the answer, read as Latin-1. Names without %XX come
// back as they are.
inline QString decode(const QString &field)
{
    return QFile::decodeName(QByteArray::fromPercentEncoding(field.toLatin1()));
}

}

#endif
