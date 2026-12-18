// SPDX-License-Identifier: BSD-3-Clause
#pragma once
#include <QStringList>
namespace RawBracket {
// Exactly two metadata paths, long followed by short. Produces JPEG + JSON.
// The lens distortion is corrected when the frames' sidecar asks for it,
// with a profile from lensProfileDirs for deviceModel (LensCorrection).
bool render(const QString &target, const QStringList &metadataPaths, int quality, QString *error,
            const QStringList &lensProfileDirs = QStringList(), const QString &deviceModel = QString());
}
