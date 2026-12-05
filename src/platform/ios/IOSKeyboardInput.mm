#include "IOSKeyboardInput.h"

#include <QString>

#import <UIKit/UIKit.h>

// An action sent to a nil target goes to the first responder, which reports
// itself here. Qt's plugin finds its own text responder the same way.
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

namespace Spool {
bool typeThroughIOSKeyboard(const QString& text)
{
    SpoolFirstResponderQuery *query = [SpoolFirstResponderQuery new];
    [UIApplication.sharedApplication sendAction:@selector(spool_reportFirstResponder:) to:nil from:query forEvent:nil];
    if (![query.responder conformsToProtocol:@protocol(UIKeyInput)])
        return false;
    // Qt's responder marks what it delivers from here as the keyboard's own
    // edit, so it does not report it back to UIKit as an outside change.
    [(id<UIKeyInput>)query.responder insertText:text.toNSString()];
    return true;
}
} // namespace Spool
