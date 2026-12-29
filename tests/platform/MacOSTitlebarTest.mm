#include "TestMain.h"
#include "TestRequire.h"
#include "platform/NativeAppWindow.h"

#include <QGuiApplication>
#include <QStyleHints>

#import <AppKit/AppKit.h>

#include <cstdlib>
#include <iostream>

namespace {
using SpoolTests::require;
}

SPOOL_TEST_MAIN("macos-titlebar")
{
    qputenv("QT_QPA_PLATFORM", "cocoa");
    QGuiApplication app(argc, argv);
    app.styleHints()->setTabFocusBehavior(Qt::TabFocusTextControls);
    Spool::NativeAppWindow window(QStringLiteral("titlebar-test"));
    require(app.styleHints()->tabFocusBehavior() == Qt::TabFocusAllControls, "keyboard navigation includes buttons");
    window.show();
    app.processEvents();
    NSWindow *native = reinterpret_cast<NSView *>(window.winId()).window;
    const NSRect frame = native.frame;
    const NSRect content = native.contentView.frame;
    require(content.size.height == frame.size.height, "content extends beneath the native titlebar");
    require(native.titlebarAppearsTransparent, "titlebar background does not obscure content");
    for (bool visible : { false, true, false, true }) {
        window.setTitlebarVisible(visible);
        app.processEvents();
        require((native.titleVisibility == NSWindowTitleVisible) == visible, "title follows playback chrome");
        for (NSWindowButton button : { NSWindowCloseButton, NSWindowMiniaturizeButton, NSWindowZoomButton })
            require([native standardWindowButton:button].hidden == !visible, "window buttons follow playback chrome");
        require(NSEqualRects(native.frame, frame) && NSEqualRects(native.contentView.frame, content),
            "hiding chrome does not resize the window or video");
    }
    return 0;
}
