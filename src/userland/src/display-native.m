// Polaris 20F66. Only intercept methods with the verified ABI.
#import <UIKit/UIKit.h>
#import <objc/runtime.h>
#import <objc/message.h>
#include <stdlib.h>
#include <string.h>
#include <math.h>

static BOOL portrait(void) {
    UIScreen *s = UIScreen.mainScreen;
    return CGSizeEqualToSize(s.bounds.size, CGSizeMake(360, 720)) && s.scale == 3;
}
static BOOL nearValue(CGFloat x, CGFloat y) {
    return fabs(x - y) < 0.51;
}
static BOOL matches(Class c, SEL s, const char *abi) {
    Method m = class_getInstanceMethod(c, s);
    return m && !strcmp(method_getTypeEncoding(m), abi);
}
static IMP intercept(Class c, const char *name, IMP fn, const char *abi) {
    SEL s = sel_registerName(name);
    if (!matches(c, s, abi)) return NULL;
    IMP old = class_getMethodImplementation(c, s);
    if (old == fn) return NULL;
    class_replaceMethod(c, s, fn, abi);
    return old;
}
#define HOOK(c, s, p, f, t)                                                                             \
    do {                                                                                                \
        if (!(p)) (p) = (void *)intercept(c, s, (IMP)f, t);                                             \
    } while (0)
static id getObject(id obj, const char *name) {
    SEL sel = sel_registerName(name);
    return matches(object_getClass(obj), sel, "@16@0:8") ? ((id(*)(id, SEL))objc_msgSend)(obj, sel)
                                                         : nil;
}
static NSString *str(id obj, const char *name) {
    id v = getObject(obj, name);
    return [v isKindOfClass:NSString.class] ? v : @"";
}
#define RECT "{CGRect={CGPoint=dd}{CGSize=dd}}"
static CGRect getRect(id obj, const char *name) {
    SEL s = sel_registerName(name);
    return matches(object_getClass(obj), s, RECT "16@0:8") ? ((CGRect(*)(id, SEL))objc_msgSend)(obj, s)
                                                           : CGRectZero;
}
static void later(unsigned ms, dispatch_block_t action) {
    dispatch_after(dispatch_time(DISPATCH_TIME_NOW, (int64_t)ms * NSEC_PER_MSEC),
                   dispatch_get_main_queue(), action);
}

// Both the display and hit testing must use the same keyboard geometry.
// Recheck the layout once for each keyboard presentation.
static __weak UIView *active;
static unsigned presentation = 1, interaction;
static char doneKey, queuedKey, switchKey, transitionKey;
static void (*layout)(UIView *, SEL), (*moved)(UIView *, SEL);
static void (*setPlane)(UIView *, SEL, id);
static void (*touchDown)(UIView *, SEL, id, id, CGPoint, id), (*touchUp)(UIView *, SEL, id, id);
static BOOL rebuilding;
// A 320-point host on the 360-point panel puts the keyboard 20 points off center.
static CGSize (*initialSize)(id, SEL, id, id, long), (*planeSize)(id, SEL, id);
static CGSize fullWidth(CGSize size) {
    if (nearValue(size.width, 320) && size.height > 160 && size.height < 310 && portrait()) {
        size.width = 360;
    }
    return size;
}
static CGSize onInitialSize(id cls, SEL s, id mode, id traits, long type) {
    CGSize size = initialSize(cls, s, mode, traits, type);
    SEL floating = sel_registerName("isFloating");
    if (matches(object_getClass(traits), floating, "B16@0:8") &&
        ((BOOL(*)(id, SEL))objc_msgSend)(traits, floating))
        return size;
    return fullWidth(size);
}
static CGSize onPlaneSize(id v, SEL s, id plane) {
    return fullWidth(planeSize(v, s, plane));
}
static void centerHost(UIView *v) {
    if (!v.window || !nearValue(v.bounds.size.width, 360) || !portrait()) return;
    CGRect r = [v convertRect:v.bounds toView:nil];
    if (!nearValue(r.origin.x, 20) || !nearValue(r.size.width, 360)) return;
    for (UIView *p = v.superview; p && p != v.window; p = p.superview) {
        CGRect f = p.frame;
        if (!nearValue(f.origin.x, 20) || !nearValue(p.superview.bounds.size.width, 360) ||
            !CGAffineTransformIsIdentity(p.transform) || f.size.height < 200 || f.size.height > 365 ||
            !(nearValue(f.size.width, 320) || nearValue(f.size.width, 360)))
            continue;
        f.origin.x = 0;
        f.size.width = 360;
        p.frame = f;
        break;
    }
}
static void alignKeyplane(UIView *view) {
    id tree = getObject(view, "keyplane");
    UIView *keys = getObject(view, "currentKeyplaneView");
    if (![keys isKindOfClass:UIView.class]) keys = nil;
    CGRect r = getRect(tree, "keyUnionFrame");
    CGRect screen = [view convertRect:view.bounds toView:nil];
    // Only compensate the measured 20-point offset of a full-width view.
    // Never apply a cumulative offset, including to one-handed keyboards.
    if (view.window && nearValue(screen.size.width, 360) && nearValue(screen.origin.x, 20) &&
        nearValue(view.frame.origin.x, 20) && nearValue(view.superview.bounds.size.width, 360) &&
        CGAffineTransformIsIdentity(view.transform)) {
        CGRect f = view.frame;
        f.origin.x = 0;
        view.frame = f;
    }
    if (keys && keys.superview == view && nearValue(keys.frame.size.width, 360) &&
        nearValue(keys.frame.origin.x, 20) && nearValue(CGRectGetMidX(r), 180) &&
        CGAffineTransformIsIdentity(keys.transform)) {
        CGRect f = keys.frame;
        f.origin.x = 0;
        keys.frame = f;
    }
}
static void schedule(UIView *view, unsigned ms) {
    if (!view || rebuilding || !portrait()) return;
    active = view;
    unsigned epoch = presentation;
    if ([objc_getAssociatedObject(view, &doneKey) unsignedIntValue] == epoch) return;
    NSNumber *pending = objc_getAssociatedObject(view, &queuedKey);
    if ([pending unsignedIntValue] == epoch && ms > 0) return;
    objc_setAssociatedObject(view, &queuedKey, @(epoch), OBJC_ASSOCIATION_RETAIN_NONATOMIC);
    __weak UIView *weak = view;
    later(ms, ^{
        UIView *v = weak;
        if (!v || epoch != presentation || v != active || !portrait()) return;
        objc_setAssociatedObject(v, &queuedKey, nil, OBJC_ASSOCIATION_RETAIN_NONATOMIC);
        if ([objc_getAssociatedObject(v, &doneKey) unsignedIntValue] == epoch) return;
        id tree = getObject(v, "keyplane");
        if (!tree || !nearValue(v.bounds.size.width, 360) || objc_getAssociatedObject(v, &switchKey))
            return;
        objc_setAssociatedObject(v, &doneKey, @(epoch), OBJC_ASSOCIATION_RETAIN_NONATOMIC);
        rebuilding = YES;
        alignKeyplane(v);
        centerHost(v);
        alignKeyplane(v);
        rebuilding = NO;
        later(400, ^{
            if (epoch == presentation && active == v && portrait()) {
                centerHost(v);
                alignKeyplane(v);
            }
        });
    });
}
static void onLayout(UIView *v, SEL s) {
    layout(v, s);
    centerHost(v);
    schedule(v, 350);
}
static void onMove(UIView *v, SEL s) {
    moved(v, s);
    if (v.window)
        schedule(v, 350);
    else if (v == active) {
        active = nil;
        presentation++;
    }
}
static NSInteger kind(NSString *name);
static void onPlane(UIView *v, SEL s, id name) {
    NSString *target = objc_getAssociatedObject(v, &transitionKey);
    if (target && [name isKindOfClass:NSString.class] && kind(name) == 1 && kind(target) > 1) {
        return;
    }
    setPlane(v, s, name);
    schedule(v, 350);
}
static void observeKeyboard(void) {
    NSNotificationCenter *nc = NSNotificationCenter.defaultCenter;
    for (NSString *event in @[
             UIKeyboardWillShowNotification, UIKeyboardDidShowNotification,
             UIKeyboardWillHideNotification
         ]) {
        [nc addObserverForName:event
                        object:nil
                         queue:NSOperationQueue.mainQueue
                    usingBlock:^(NSNotification *n) {
                        if (!portrait()) return;
                        BOOL did = [n.name isEqual:UIKeyboardDidShowNotification];
                        if (!did) {
                            presentation++;
                            interaction++;
                            if (active)
                                objc_setAssociatedObject(active, &switchKey, nil,
                                                         OBJC_ASSOCIATION_RETAIN_NONATOMIC);
                        }
                        if ([n.name isEqual:UIKeyboardWillHideNotification]) return;
                        schedule(active, did ? 0 : 370);
                    }];
    }
}

// More is a control. keyplaneForKey: would only identify its source plane.
// Defer the repair until after UIKit has processed both touch events.
static NSInteger kind(NSString *name) {
    NSString *n = name.lowercaseString;
    if ([n containsString:@"symbol"] || [n containsString:@"more-punctuation"]) return 3;
    if ([n containsString:@"number"] || [n containsString:@"numeric"] ||
        [n containsString:@"punctuation"])
        return 2;
    if ([n containsString:@"letter"] || [n containsString:@"alphabetic"]) return 1;
    return 0;
}
static id findPlane(UIView *v, NSString *name) {
    SEL s = sel_registerName("keyplaneNamed:");
    if (!name.length || !matches(object_getClass(v), s, "@24@0:8@16")) return nil;
    return ((id(*)(id, SEL, id))objc_msgSend)(v, s, name);
}
static void repairSwitch(UIView *v, NSArray *request) {
    NSString *before = request[0];
    NSString *now = str(v, "keyplaneName");
    NSInteger target = [request[1] integerValue];
    if (![before isEqual:now] || kind(now) == target) {
        alignKeyplane(v);
        return;
    }
    id source = getObject(v, "keyplane");
    NSString *base = target == 1   ? @"small-letters"
                     : target == 2 ? @"numbers-and-punctuation"
                                   : @"symbols";
    NSArray *names = @[ request[2], request[3], [base stringByAppendingString:@"-small-display"], base ];
    NSString *selected = nil;
    for (NSString *candidate in names) {
        if (!candidate.length || [candidate isEqual:now]) continue;
        id plane = findPlane(v, candidate);
        if (!plane || plane == source) continue;
        if (kind(candidate) == target || kind(str(plane, "name")) == target) {
            selected = candidate;
            break;
        }
    }
    if (!selected) {
        id planes = getObject(getObject(v, "keyboard"), "subtrees");
        if ([planes isKindOfClass:NSArray.class]) {
            for (id plane in planes) {
                NSString *n = str(plane, "name");
                if (plane != source &&
                    [n rangeOfString:base options:NSCaseInsensitiveSearch].location != NSNotFound &&
                    findPlane(v, n) == plane) {
                    selected = n;
                    break;
                }
            }
        }
    }
    if (selected && setPlane) {
        // This is post-release. Do not set a pre-touch plane for automatic revert.
        objc_setAssociatedObject(v, &transitionKey, selected, OBJC_ASSOCIATION_COPY_NONATOMIC);
        @try {
            onPlane(v, sel_registerName("setKeyplaneName:"), selected);
        } @finally {
            objc_setAssociatedObject(v, &transitionKey, nil, OBJC_ASSOCIATION_RETAIN_NONATOMIC);
        }
        alignKeyplane(v);
    }
}
static void down(UIView *v, SEL s, id key, id info, CGPoint point, id context) {
    interaction++;
    objc_setAssociatedObject(v, &switchKey, nil, OBJC_ASSOCIATION_RETAIN_NONATOMIC);
    if (portrait()) {
        NSString *name = str(key, "name");
        NSString *label = str(key, "displayString");
        BOOL more = [name localizedCaseInsensitiveContainsString:@"More"];
        BOOL sym = [label isEqual:@"#+="] || [label isEqual:@"符号"];
        if (more || sym || [label isEqual:@"123"] || [label isEqual:@"ABC"]) {
            NSString *before = str(v, "keyplaneName");
            NSInteger target = sym                        ? 3
                               : [label hasPrefix:@"123"] ? 2
                               : [label isEqual:@"ABC"]   ? 1
                               : kind(before) == 1        ? 2
                                                          : 1;
            id plane = getObject(v, "keyplane");
            NSString *alt = str(plane, sym ? "shiftAlternateKeyplaneName" : "alternateKeyplaneName");
            NSArray *request = @[ before, @(target), str(key, "representedString"), alt ];
            objc_setAssociatedObject(v, &switchKey, request, OBJC_ASSOCIATION_RETAIN_NONATOMIC);
        }
        // No geometry rebuild in the middle of a tap.
        objc_setAssociatedObject(v, &doneKey, @(presentation), OBJC_ASSOCIATION_RETAIN_NONATOMIC);
    }
    touchDown(v, s, key, info, point, context);
}
static void up(UIView *v, SEL s, id info, id context) {
    NSArray *request = objc_getAssociatedObject(v, &switchKey);
    unsigned serial = interaction;
    touchUp(v, s, info, context);
    if (!request) return;
    objc_setAssociatedObject(v, &switchKey, nil, OBJC_ASSOCIATION_RETAIN_NONATOMIC);
    later(75, ^{
        if (serial == interaction && portrait() && active == v) repairSwitch(v, request);
    });
}

// The two 2x2 widgets have 141 pt content plus a 14 pt label. Align their
// inner edges with the 56 pt icons, retaining the system's vertical grid.
typedef struct {
    unsigned short cols, rows;
} Grid;
typedef struct {
    long row, column;
} Cell;
static CGPoint (*origin)(id, SEL, unsigned long, unsigned long, Grid, id);
static CGRect (*cell)(id, SEL, Cell, id, unsigned long);
static void (*listLayout)(UIView *, SEL);
static CGFloat aligned(CGFloat x) {
    if (nearValue(x, 34)) return 68.0 / 3;
    if (nearValue(x, 185)) return 589.0 / 3;
    return x;
}
static CGPoint gridOrigin(id v, SEL s, unsigned long row, unsigned long col, Grid grid, id metrics) {
    CGPoint p = origin(v, s, row, col, grid, metrics);
    if (!row && (col == 0 || col == 2) && grid.cols == 2 && grid.rows == 2 && portrait())
        p.x = aligned(p.x);
    return p;
}
static CGRect cellRect(id v, SEL s, Cell pos, id metrics, unsigned long opts) {
    CGRect f = cell(v, s, pos, metrics, opts);
    if (nearValue(f.size.width, 141) && nearValue(f.origin.y, 59.667) && portrait())
        f.origin.x = aligned(f.origin.x);
    return f;
}
static void alignList(UIView *list) {
    if (!list.window || !CGSizeEqualToSize(list.bounds.size, CGSizeMake(360, 720)) || !portrait())
        return;
    for (UIView *icon in list.subviews) {
        if (![icon isKindOfClass:objc_getClass("SBIconView")] ||
            !CGAffineTransformIsIdentity(icon.transform))
            continue;
        CGRect f = icon.frame;
        if (!nearValue(f.size.width, 141) || !nearValue(f.size.height, 155) ||
            !nearValue(f.origin.y, 59.667))
            continue;
        CGFloat x = aligned(f.origin.x);
        if (x != f.origin.x) {
            CGPoint c = icon.center;
            c.x += x - f.origin.x;
            icon.center = c;
        }
    }
}
static void onList(UIView *v, SEL s) {
    listLayout(v, s);
    alignList(v);
}

// Move the common shutter reference used by both preview and controls.
// Never translate the video layer independently of its crop/mask.
static CGRect (*shutter)(id, SEL), (*viewport)(id, SEL, long, BOOL, BOOL);
static CGRect onShutter(id v, SEL s) {
    CGRect f = shutter(v, s);
    if (nearValue(f.origin.y, 642) && nearValue(f.size.height, 66) && portrait()) {
        f.origin.y = 612;
    }
    return f;
}
static CGRect onViewport(id v, SEL s, long aspect, BOOL drawer, BOOL expanded) {
    CGRect f = viewport(v, s, aspect, drawer, expanded);
    if (nearValue(f.size.width, 360) && nearValue(f.size.height, 480) && portrait()) {
        if (nearValue(f.origin.y, 123.667)) f.origin.y = 281.0 / 3;
    }
    return f;
}
static void alignIconLists(UIView *v, int depth) {
    if (depth > 19 || v.hidden) return;
    if ([v isKindOfClass:objc_getClass("SBIconListView")]) {
        alignList(v);
        return;
    }
    for (UIView *child in v.subviews)
        alignIconLists(child, depth + 1);
}

// Center the 320-point module collection within the 360-point scroll view.
// Leave the full-width header, status bar and background in place.
static void (*ccLayout)(id, SEL);
static void centerCC(id vc) {
    UIView *container = getObject(vc, "overlayContainerView");
    if (![container isKindOfClass:UIView.class]) return;
    UIView *parent = container.superview;
    if (!parent || !CGAffineTransformIsIdentity(container.transform)) return;
    CGFloat screenW = parent.bounds.size.width;
    CGRect f = container.frame;
    if (f.size.width < 1 || f.size.width > screenW - 0.5) return;
    CGFloat x = (screenW - f.size.width) * 0.5;
    if (fabs(f.origin.x - x) < 0.25) return;
    f.origin.x = x;
    container.frame = f;
    UIScrollView *scroll = getObject(vc, "overlayScrollView");
    if ([scroll isKindOfClass:UIScrollView.class] && scroll.contentSize.width + 0.5 < screenW) {
        CGSize size = scroll.contentSize;
        size.width = screenW;
        scroll.contentSize = size;
    }
}
static void onCCLayout(id vc, SEL s) {
    ccLayout(vc, s);
    centerCC(vc);
}
static unsigned ccRetry;
static void retryCCHook(void) {
    if (ccLayout || ccRetry++ >= 20) return;
    later(3000, ^{
        Class c = objc_getClass("CCUIModularControlCenterOverlayViewController");
        if (c) HOOK(c, "viewWillLayoutSubviews", ccLayout, onCCLayout, "v16@0:8");
        if (!ccLayout) retryCCHook();
    });
}
static void install(void) {
    const char *process = getprogname();
    if (!strcmp(process, "Camera")) {
        Class c = objc_getClass("CAMFullscreenViewfinderLayout");
        HOOK(c, "alignmentRectForShutterControl", shutter, onShutter, RECT "16@0:8");
        HOOK(c, "viewportFrameForAspectRatio:usingAppDrawer:accessoryAreaExpanded:", viewport,
             onViewport, RECT "32@0:8q16B24B28");
    } else {
        if (!strcmp(process, "SpringBoard")) {
            Class cc = objc_getClass("CCUIModularControlCenterOverlayViewController");
            if (cc) HOOK(cc, "viewWillLayoutSubviews", ccLayout, onCCLayout, "v16@0:8");
            Class c = objc_getClass("SBIconListView");
            HOOK(c, "_overrideOriginForIconAtRowIndex:columnIndex:gridSize:metrics:", origin, gridOrigin,
                 "{CGPoint=dd}44@0:8Q16Q24{SBHIconGridSize=SS}32@36");
            HOOK(c, "rectForCellAtIconCoordinate:metrics:options:", cell, cellRect,
                 RECT "48@0:8{SBIconCoordinate=qq}16@32Q40");
            HOOK(c, "layoutSubviews", listLayout, onList, "v16@0:8");
        }
        Class k = objc_getClass("UIKeyboardLayoutStar");
        HOOK(object_getClass(k), "keyboardSizeForInputMode:screenTraits:keyboardType:", initialSize,
             onInitialSize, "{CGSize=dd}40@0:8@16@24q32");
        HOOK(k, "sizeForKeyplane:", planeSize, onPlaneSize, "{CGSize=dd}24@0:8@16");
        HOOK(k, "layoutSubviews", layout, onLayout, "v16@0:8");
        HOOK(k, "didMoveToWindow", moved, onMove, "v16@0:8");
        HOOK(k, "setKeyplaneName:", setPlane, onPlane, "v24@0:8@16");
        HOOK(k, "touchUp:executionContext:", touchUp, up, "v32@0:8@16@24");
        if (touchUp)
            HOOK(k, "touchDownWithKey:withTouchInfo:atPoint:executionContext:", touchDown, down,
                 "v56@0:8@16@24{CGPoint=dd}32@48");
        static BOOL observing;
        if (layout && !observing) {
            observing = YES;
            observeKeyboard();
        }
    }
}
__attribute__((constructor)) static void start(void) {
    @autoreleasepool {
        install();
    }
    if (!strcmp(getprogname(), "SpringBoard")) retryCCHook();
    for (unsigned ms = 1000; ms <= 7000; ms += 3000)
        later(ms, ^{
            install();
            if (!strcmp(getprogname(), "SpringBoard")) {
                for (UIScene *scene in UIApplication.sharedApplication.connectedScenes) {
                    if ([scene isKindOfClass:UIWindowScene.class])
                        for (UIWindow *w in ((UIWindowScene *)scene).windows)
                            alignIconLists(w, 0);
                }
            }
        });
}
