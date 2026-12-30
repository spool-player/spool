#pragma once

#include "TestMain.h"
#include "TestRequire.h"

#include <QDir>
#include <QFile>
#include <QTemporaryDir>

namespace SpoolTests {

// The folder and hub tests count these four tracks. Other media fixtures
// (such as the player's subtitles.ts) must not become library items.
inline QString localLibraryFixture(const QTemporaryDir& root)
{
    const QDir source(fixturePath("tests/media/fixtures"));
    const QDir library(root.filePath(QStringLiteral("fixtures")));
    require(root.isValid() && QDir().mkpath(library.path()), "private library directory");
    for (const auto *name :
        { "audio.flac", "direct-mpeg2.mkv", "remux-h264.mp4", "transcode-0.ts", "subtitle.vtt", "transcode.m3u8" })
        require(QFile::copy(source.filePath(name), library.filePath(name)), "copy library fixture");
    return library.path();
}

} // namespace SpoolTests
