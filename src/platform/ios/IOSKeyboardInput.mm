#include "IOSKeyboardInput.h"

#include <QString>
#include <QWindow>

#import <UIKit/UIKit.h>

// An action sent to a nil target goes to the key window's first responder,
// which reports itself here. Qt's plugin finds its own text responder the
// same way.
@interface SpoolFirstResponderQuery : NSObject
@property (nonatomic, strong) UIResponder *responder;
@end

@implementation SpoolFirstResponderQuery
@end

@interface UIResponder (SpoolFirstResponderQuery)
- (void)spool_reportFirstResponder:(SpoolFirstResponderQuery *)query;
@end

@implementation UIResponder (SpoolFirstResponderQuery)
- (void)spool_reportFirstResponder:(SpoolFirstResponderQuery *)query
{
    if (self.isFirstResponder)
        query.responder = self;
}
@end

namespace {
UIView *windowView(QWindow *window)
{
    return (__bridge UIView *)reinterpret_cast<void *>(window->winId());
}

// The keyboard's target, if it is a text responder acting for this window:
// Qt's responder hands unhandled events on to the window's view.
id<UIKeyInput> textResponder(UIView *view)
{
    SpoolFirstResponderQuery *query = [SpoolFirstResponderQuery new];
    [UIApplication.sharedApplication sendAction:@selector(spool_reportFirstResponder:) to:nil from:query forEvent:nil];
    if (![query.responder conformsToProtocol:@protocol(UIKeyInput)])
        return nil;
    for (UIResponder *next = query.responder.nextResponder; next; next = next.nextResponder) {
        if (next == view)
            return (id<UIKeyInput>)query.responder;
    }
    return nil;
}
}

namespace Spool {
IOSKeyboardTarget iosKeyboardTarget(QWindow *window)
{
    UIView *view = windowView(window);
    if (!view.window.isKeyWindow)
        return IOSKeyboardTarget::WindowNotKey;
    return textResponder(view) ? IOSKeyboardTarget::Ready : IOSKeyboardTarget::NoTextResponder;
}

bool typeThroughIOSKeyboard(QWindow *window, const QString& text)
{
    id<UIKeyInput> responder = textResponder(windowView(window));
    if (!responder)
        return false;
    // Qt's responder marks what it delivers from here as the keyboard's own
    // edit, so it does not report it back to UIKit as an outside change.
    [responder insertText:text.toNSString()];
    return true;
}
} // namespace Spool
