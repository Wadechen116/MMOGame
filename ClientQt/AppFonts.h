#pragma once

#include <QApplication>
#include <QDir>
#include <QFontDatabase>
#ifdef Q_OS_WIN
#include <qt_windows.h>
#endif

namespace mmo::qtclient {
inline void configureOffscreenFonts()
{
#ifdef Q_OS_WIN
    // The offscreen platform has no Windows font database. Use system fonts
    // in place; do not redistribute Windows font files with the application.
    if (QGuiApplication::platformName() != QStringLiteral("offscreen")) return;
    wchar_t directory[MAX_PATH]{};
    const UINT length = GetWindowsDirectoryW(directory,MAX_PATH);
    if (!length || length >= MAX_PATH) return;
    const QDir fonts(QString::fromWCharArray(directory)+QStringLiteral("/Fonts"));
    QStringList families;
    for (const auto& name : {QStringLiteral("segoeui.ttf"),QStringLiteral("msjh.ttc"),QStringLiteral("seguisym.ttf")}) {
        const int id = QFontDatabase::addApplicationFont(fonts.filePath(name));
        families.append(QFontDatabase::applicationFontFamilies(id));
    }
    families.removeDuplicates();
    if (!families.isEmpty()) {
        QFont font; font.setFamilies(families); font.setPointSize(10); QApplication::setFont(font);
    }
#endif
}
} // namespace mmo::qtclient
