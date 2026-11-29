// SPDX-License-Identifier: EUPL-1.2
#pragma once

#include "core/settings.h"

#include <QCoreApplication>
#include <QDesktopServices>
#include <QMessageBox>
#include <QUrl>

namespace tb {

// Opening a file or a link starts another program, whichever the desktop has
// picked: the same refusal as a game when code execution is forbidden.
inline void openExternal(const QUrl &url)
{
    if (codeExecutionAllowed())
        QDesktopServices::openUrl(url);
    else
        QMessageBox::information(nullptr, QCoreApplication::applicationName(), codeExecutionRefusal());
}

} // namespace tb
