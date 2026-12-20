#import <AppKit/AppKit.h>
#import <QuartzCore/CAMetalLayer.h>
#import <QuartzCore/CAMetalDisplayLink.h> // macOS 14+; replaces CVDisplayLink

#include "platform/Window.hpp"

#include <set>

#include "core/ui/Viewport.hpp"
#include "render/Renderer.hpp"

#include <QuartzCore/QuartzCore.hpp> // metal-cpp decl of CA::MetalLayer (no impl defines here!)

#include <cctype>
#include <chrono>
#include <cmath>
#include <functional>
#include <utility>

namespace {

[[nodiscard]] rm::KeyModifiers rmKeyModifiers(NSEventModifierFlags flags) {
    return {
        .shift = (flags & NSEventModifierFlagShift) != 0,
        .command = (flags & NSEventModifierFlagCommand) != 0,
        .control = (flags & NSEventModifierFlagControl) != 0,
        .option = (flags & NSEventModifierFlagOption) != 0,
    };
}

} // namespace

// Thin ObjC delegate that forwards vsync callbacks into the C++ Renderer.
// CAMetalDisplayLink (macOS 14+) is the modern replacement for the
// deprecated CVDisplayLink callback dance.
// NOTE: Objective-C declarations are only allowed at global scope, so this
// deliberately cannot live in an anonymous namespace — the RM prefix is the
// namespacing mechanism here, per Cocoa convention.
@interface RMDisplayLinkDelegate : NSObject <CAMetalDisplayLinkDelegate>
// Not owned — the Renderer lives in Window::Impl, which outlives the link
// because Impl invalidates the link before destroying the renderer.
@property(nonatomic, assign) rm::Renderer* renderer;
// Points at Window::Impl's own callback object, so installing one later is
// visible here without re-plumbing. A pointer rather than a copy because
// Window::Impl is private and cannot be named from this global scope.
@property(nonatomic, assign) const std::function<void(float)>* frameCallback;
@end

@implementation RMDisplayLinkDelegate {
    // Seconds, from the same monotonic clock the renderer uses. Zero until the
    // first frame, whose delta is meaningless.
    double _lastFrameSeconds;
}

- (void)metalDisplayLink:(CAMetalDisplayLink*)link
            needsUpdate:(CAMetalDisplayLinkUpdate*)update {
    const double now =
        std::chrono::duration<double>(std::chrono::steady_clock::now().time_since_epoch())
            .count();
    const double elapsed = _lastFrameSeconds > 0.0 ? now - _lastFrameSeconds : 0.0;
    _lastFrameSeconds = now;

    // Opened before the callback and closed by drawFrame below: the callback is
    // where setInstances runs, and that needs a ring slot the GPU has finished
    // with. Always paired, whether or not anyone installed a callback.
    self.renderer->beginFrame();

    if (self.frameCallback != nullptr && *self.frameCallback) {
        (*self.frameCallback)(static_cast<float>(elapsed));
    }

    // The drawable comes from the update — with CAMetalDisplayLink, calling
    // -nextDrawable yourself throws CAMetalLayerInvalidOperation.
    self.renderer->drawFrame((__bridge CA::MetalDrawable*)update.drawable);
}
@end

// Content view that hosts the CAMetalLayer and turns mouse input into camera
// motion. A plain NSView would work for display, but only a first responder
// receives -mouseDragged: and -scrollWheel:.
//
// Both handlers run on the main thread, and the display link is attached to the
// main run loop, so drawFrame observes the camera on that same thread — no
// synchronisation is needed. That invariant is documented on Renderer::camera().
@interface RMTerrainView : NSView
@property(nonatomic, assign) rm::Renderer* renderer;  // not owned
// Window::Impl's click callback, by pointer — see RMDisplayLinkDelegate.
@property(nonatomic, assign)
    const std::function<void(const rm::Ray&, rm::MouseButton, rm::MouseModifiers)>* clickCallback;
@property(nonatomic, assign) const std::function<void(rm::KeyEvent)>* keyCallback;
@property(nonatomic, assign) const std::function<bool(float)>* scrollCallback;
@property(nonatomic, assign) const std::function<bool()>* leftDragClaim;
@property(nonatomic, assign) std::set<rm::Key>* heldKeys;
/// The player's requested multiplier on automatic size — `--ui-scale`. 1 is automatic.
@property(nonatomic, assign) float userHudScale;
@property(nonatomic, assign) float simulatedBacking;
/// Only the explicit test helper opts into click-through while the app is inactive.
@property(nonatomic, assign) BOOL injectingMouseClick;
/// The app's per-frame cursor choice. resetCursorRects turns it into an AppKit rect.
@property(nonatomic, assign) rm::CursorStyle cursorStyle;

/// Re-derives the layer's drawableSize from bounds x contentsScale.
- (void)rmSyncDrawableSize;

/// The left button's live state, for Window's per-frame polling. See the ivars.
- (BOOL)leftDown;
- (std::array<float, 2>)leftDownAtPoint;

/// One value shared by layout, input, projection, font rasterization, and safe-area anchoring.
- (rm::ui::UiViewport)rmUiViewport;
- (void)rmSyncUiViewport;
@end

@implementation RMTerrainView {
    // Points travelled since the current button went down. A press and release
    // that stayed under the slop is a click; anything more was a camera drag
    // and must not also fire an order.
    CGFloat _travelSincePress;

    // The left button's live state, POLLED by the app per frame (Window::leftMouseHeld)
    // rather than delivered as drag events — the interface is rebuilt per frame anyway, so
    // a drag is two facts: is the button down, and where did the press begin. The origin is
    // kept in logical points. The frame's UiViewport converts it beside the hit tests.
    BOOL _leftDown;
    std::array<float, 2> _leftDownAtPoint;

    // An ordinary RTS order is reported on press for minimum latency. Shift-right stays
    // release-gated because that same gesture may become either a queued order or a pan.
    BOOL _rightReportedOnDown;
    NSEventModifierFlags _rightModifiersAtPress;
}

- (BOOL)acceptsFirstResponder {
    return YES;
}

/// The view covers the whole window, so ONE cursor rect over the bounds is the whole
/// answer — AppKit re-invokes this on resize and whenever setCursorStyle invalidates.
- (void)resetCursorRects {
    [super resetCursorRects];
    [self addCursorRect:self.bounds
                 cursor:self.cursorStyle == rm::CursorStyle::Crosshair
                            ? NSCursor.crosshairCursor
                            : NSCursor.arrowCursor];
}

- (BOOL)acceptsFirstMouse:(NSEvent*)event {
    return self.injectingMouseClick || [super acceptsFirstMouse:event];
}

/// Keeps the CAMetalLayer's drawableSize equal to bounds x contentsScale.
///
/// CAMetalLayer does NOT do this itself: drawableSize is computed once, at the first
/// -nextDrawable, and then LATCHES — a later frame change leaves it at the old value
/// (measured: shrink the layer from 1600x900 to 900x500 and the next drawable is still
/// 3200x1800). MTKView resyncs it on every resize for exactly this reason, and a raw
/// layer-hosting view has to do the same by hand.
///
/// Skipping the sync was the resize bug: the scene kept rendering into the startup-sized
/// drawable while the HUD was laid out for the window's new size, so everything anchored to
/// the bottom or right edge — minimap, build tray, roster, clock — slid off the visible area.
- (void)rmSyncDrawableSize {
    CAMetalLayer* metalLayer = static_cast<CAMetalLayer*>(self.layer);
    if (metalLayer == nil) {
        return;
    }
    const CGFloat scale = metalLayer.contentsScale > 0.0 ? metalLayer.contentsScale : 1.0;
    const CGSize want = CGSizeMake(self.bounds.size.width * scale,
                                   self.bounds.size.height * scale);
    if (want.width >= 1.0 && want.height >= 1.0
        && !CGSizeEqualToSize(metalLayer.drawableSize, want)) {
        metalLayer.drawableSize = want;
    }
}

- (rm::ui::UiViewport)rmUiViewport {
    const float width = static_cast<float>(std::max(self.bounds.size.width, 1.0));
    const float height = static_cast<float>(std::max(self.bounds.size.height, 1.0));
    const CGFloat backing = self.simulatedBacking > 0.0f ? self.simulatedBacking :
        self.window != nil && self.window.backingScaleFactor > 0.0
            ? self.window.backingScaleFactor
            : 1.0;
    const NSEdgeInsets insets = self.safeAreaInsets;
    const float left = static_cast<float>(std::max(insets.left, 0.0));
    const float top = static_cast<float>(std::max(insets.top, 0.0));
    const float right = static_cast<float>(std::max(insets.right, 0.0));
    const float bottom = static_cast<float>(std::max(insets.bottom, 0.0));
    return rm::ui::UiViewport::withSafeContent(
        width, height, static_cast<float>(backing),
        {left, top, std::max(0.0f, width - left - right),
         std::max(0.0f, height - top - bottom)},
        self.userHudScale > 0.0f ? self.userHudScale : 1.0f);
}

- (void)rmSyncUiViewport {
    if (self.renderer == nullptr) {
        return;
    }
    self.renderer->setUiViewport([self rmUiViewport]);
}

/// Every resize comes through here, live-drag steps included.
- (void)setFrameSize:(NSSize)newSize {
    [super setFrameSize:newSize];
    [self rmSyncDrawableSize];
    // The magnification is a function of the bounds, so a resize changes it — and the faces
    // are rasterised for it. Without this a window dragged larger keeps its old atlas and the
    // text alone stays the size it was while every rectangle around it grows.
    [self rmSyncUiViewport];
}

/// The window changed screens (or the screen changed scale): re-match the backing scale, or
/// the render is silently half resolution on the new display — and then resync the drawable,
/// because contentsScale is the other half of its size.
- (void)viewDidChangeBackingProperties {
    [super viewDidChangeBackingProperties];
    CAMetalLayer* metalLayer = static_cast<CAMetalLayer*>(self.layer);
    if (metalLayer != nil && self.window != nil && self.window.backingScaleFactor > 0.0) {
        metalLayer.contentsScale = self.simulatedBacking > 0.0f
            ? self.simulatedBacking : self.window.backingScaleFactor;
        [self rmSyncUiViewport];
    }
    [self rmSyncDrawableSize];
}

/// How far the pointer may move between press and release and still count as a
/// click, in points. A few points absorbs the shake of an ordinary click
/// without swallowing a deliberate drag — the same order of magnitude as
/// AppKit's own drag thresholds.
static constexpr CGFloat kClickSlopPoints = 3.0;

/// A point in WINDOW coordinates, in AppKit logical points with a top-left origin. See
/// `MouseModifiers::pointX` and ADR-057.
///
/// ONE FUNCTION, called by both the click path and `Window::cursor`, because the two must agree
/// exactly: a cell that lights under the cursor and a cell that a click acts on have to be the
/// same cell, and two copies of a conversion that must agree are two copies that will not.
static std::array<float, 2> viewPointIn(NSView* view, NSPoint windowPoint) {
    const NSPoint local = [view convertPoint:windowPoint fromView:nil];
    // Flipped because the view is bottom-left and the HUD lays out from the top. No backing
    // scale here; UiViewport performs the separate authored-HUD conversion later.
    return {{static_cast<float>(local.x),
             static_cast<float>(view.bounds.size.height - local.y)}};
}

/// Turns a mouse event into a world ray and hands it to the app.
- (void)reportClick:(NSEvent*)event button:(rm::MouseButton)button {
    [self reportClick:event button:button modifierFlags:event.modifierFlags];
}

/// The deferred Shift-right path keeps the press-time modifiers: changing a key halfway through
/// a click must not turn a queued order into a plain one, or an order into a camera pan.
- (void)reportClick:(NSEvent*)event
              button:(rm::MouseButton)button
       modifierFlags:(NSEventModifierFlags)modifierFlags {
    if (self.renderer == nullptr || self.clickCallback == nullptr || !*self.clickCallback) {
        return;
    }

    // Window coordinates to this view's, which are bottom-left origin and in
    // POINTS — the same units screenRay wants. Handing it backing pixels here
    // is the classic Retina bug: picking would work only in the lower-left
    // quarter of the window.
    const NSPoint local = [self convertPoint:event.locationInWindow fromView:nil];

    const rm::Ray ray = rm::screenRay(self.renderer->camera(), static_cast<float>(local.x),
                                      static_cast<float>(local.y),
                                      static_cast<float>(self.bounds.size.width),
                                      static_cast<float>(self.bounds.size.height));
    const std::array<float, 2> point = viewPointIn(self, event.locationInWindow);
    const rm::MouseModifiers mods{
        .pointX = point[0],
        .pointY = point[1],
        .shift = (modifierFlags & NSEventModifierFlagShift) != 0,
        .command = (modifierFlags & NSEventModifierFlagCommand) != 0,
        .control = (modifierFlags & NSEventModifierFlagControl) != 0,
        .option = (modifierFlags & NSEventModifierFlagOption) != 0,
        .clicks = static_cast<int>(event.clickCount),
    };
    (*self.clickCallback)(ray, button, mods);
}

/// Extracts one layout-aware unichar, lowercased, from an AppKit event.
///
/// Kept as a unichar rather than an ASCII char so private-use keys survive —
/// arrows arrive as 0xF700+ (`NSUpArrowFunctionKey`), which a `char` silently
/// drops. `keyEventForUnichar` immediately turns the result into the
/// platform-neutral key, phase, repeat, and modifier vocabulary.
///
/// Nothing is passed to super, so AppKit does not beep at an unhandled key.
- (unichar)unicharFor:(NSEvent*)event {
    NSString* characters = event.charactersIgnoringModifiers;
    if (characters.length == 0) {
        return 0;
    }
    // AppKit's charactersIgnoringModifiers still applies Shift. Resolve shifted
    // number-row symbols against the active keyboard layout, not a US symbol table.
    if ((event.modifierFlags & NSEventModifierFlagShift) != 0) {
        NSString* plain = [event charactersByApplyingModifiers:0];
        if (plain.length == 1) {
            const unichar digit = [plain characterAtIndex:0];
            if (digit >= '0' && digit <= '9') return digit;
        }
    }
    const unichar first = [characters characterAtIndex:0];
    if (first > 127) {
        return first;  // arrows and friends — not something `tolower` understands
    }
    return static_cast<unichar>(std::tolower(static_cast<int>(first)));
}

- (void)keyDown:(NSEvent*)event {
    const std::optional<rm::KeyEvent> keyEvent = rm::keyEventForUnichar(
        [self unicharFor:event], rm::KeyPhase::Press, event.isARepeat,
        rmKeyModifiers(event.modifierFlags));
    if (!keyEvent) {
        return;
    }

    // The HELD set first, and it is updated even when nothing is listening: the state has
    // to be right whether or not a callback happens to be installed, or a key held while
    // a mode changes is stuck down forever.
    //
    if (self.heldKeys != nullptr) {
        self.heldKeys->insert(keyEvent->key);
    }

    // Repeats are still delivered: current tapped bindings repeat, while held movement polls the
    // set above and therefore cannot accelerate with AppKit's repeat cadence.
    if (self.keyCallback != nullptr && *self.keyCallback) {
        (*self.keyCallback)(*keyEvent);
    }
}

- (void)keyUp:(NSEvent*)event {
    const std::optional<rm::KeyEvent> keyEvent = rm::keyEventForUnichar(
        [self unicharFor:event], rm::KeyPhase::Release, false,
        rmKeyModifiers(event.modifierFlags));
    if (!keyEvent) {
        return;
    }
    if (self.heldKeys != nullptr) {
        self.heldKeys->erase(keyEvent->key);
    }
    if (self.keyCallback != nullptr && *self.keyCallback) {
        (*self.keyCallback)(*keyEvent);
    }
}

- (void)mouseDown:(NSEvent*)event {
    _travelSincePress = 0.0;
    _leftDown = YES;
    // LOGICAL POINTS, matching `cursor()`: UiViewport converts both the press and current point
    // before the band-select and panel hit tests compare them with projected world positions.
    _leftDownAtPoint = viewPointIn(self, event.locationInWindow);
}

- (void)mouseUp:(NSEvent*)event {
    _leftDown = NO;
    if (_travelSincePress <= kClickSlopPoints) {
        [self reportClick:event button:rm::MouseButton::Left];
    }
}

- (BOOL)leftDown {
    return _leftDown;
}

- (std::array<float, 2>)leftDownAtPoint {
    return _leftDownAtPoint;
}

- (void)rightMouseDown:(NSEvent*)event {
    // macOS turns a Control-click into a RIGHT-button event before the app sees it
    // (AppKit's secondary-click emulation). The game binds Control-click itself — add all
    // of this type to the selection — so the emulation is undone here and the click goes
    // down the ordinary left path, control flag still in its modifiers. A real right
    // button reports buttonNumber 1 and keeps its meaning even with Control held; the
    // emulated one keeps buttonNumber 0.
    if (event.buttonNumber == 0
        && (event.modifierFlags & NSEventModifierFlagControl) != 0) {
        [self mouseDown:event];
        return;
    }
    _travelSincePress = 0.0;
    _rightModifiersAtPress = event.modifierFlags;
    _rightReportedOnDown =
        (_rightModifiersAtPress & NSEventModifierFlagShift) == 0;
    if (_rightReportedOnDown) {
        [self reportClick:event button:rm::MouseButton::Right];
    }
}

- (void)rightMouseUp:(NSEvent*)event {
    // The other half of the undo above: an emulated press went down the left path, so its
    // release must too, or the left button reads as held forever.
    if (event.buttonNumber == 0
        && (event.modifierFlags & NSEventModifierFlagControl) != 0) {
        [self mouseUp:event];
        return;
    }
    if (!_rightReportedOnDown && _travelSincePress <= kClickSlopPoints) {
        [self reportClick:event
                    button:rm::MouseButton::Right
             modifierFlags:_rightModifiersAtPress];
    }
}

- (void)mouseDragged:(NSEvent*)event {
    _travelSincePress += std::abs(event.deltaX) + std::abs(event.deltaY);
    if (self.renderer == nullptr) {
        return;
    }
    // Shift is the trackpad's way in: a right-drag needs a second button, and a
    // two-finger click-drag on a trackpad is awkward enough that binding pan to
    // it alone would leave laptop use without a pan at all — UNLESS the app owns
    // the gesture: an armed build shift-drags to paint an array of sites, and a
    // camera that walks the ground away mid-paint breaks the drag.
    if ((event.modifierFlags & NSEventModifierFlagShift) != 0) {
        if (self.leftDragClaim == nullptr || !(*self.leftDragClaim)()) {
            [self panBy:event];
        }
        return;
    }

    // ROTATION IS HELD BEHIND SPACE, because left-drag belongs to selection in an RTS and
    // a camera that swings when you meant to select is the single most disorienting thing
    // an RTS camera can do. Space is the modal key: hold it and the mouse turns the view,
    // let go and the view returns to overhead (see the space handler in main).
    if (self.heldKeys == nullptr || !self.heldKeys->contains(rm::Key::Space)) {
        return;
    }

    // Tuned so a drag across the window is a little under a half-turn. Dragging
    // right swings the camera right (the world appears to move left), which is
    // the convention Recoil and most RTS cameras use.
    constexpr float kRadiansPerPoint = 0.008f;
    self.renderer->camera().orbit(static_cast<float>(-event.deltaX) * kRadiansPerPoint,
                                  static_cast<float>(event.deltaY) * kRadiansPerPoint);
}

// Right-drag pans only with a modifier. Bare right-drag is left alone because the press has
// already reported its order; waiting to distinguish it from a drag was avoidable input latency.
- (void)rightMouseDragged:(NSEvent*)event {
    _travelSincePress += std::abs(event.deltaX) + std::abs(event.deltaY);
    if ((_rightModifiersAtPress & NSEventModifierFlagShift) != 0) {
        [self panBy:event];
    }
}

// Drags the ground under the cursor, rather than nudging the camera by a tuned
// constant. Because the step is derived from the frustum's width at the target
// (OrbitCamera::elmosPerPoint), terrain keeps pace with the pointer at every
// zoom level — there is no sensitivity constant here to get wrong.
- (void)panBy:(NSEvent*)event {
    if (self.renderer == nullptr) {
        return;
    }
    rm::OrbitCamera& camera = self.renderer->camera();
    const float scale = camera.elmosPerPoint(static_cast<float>(self.bounds.size.height));

    // Both signs are negated because the camera moves opposite to the ground:
    // pulling the terrain right means walking the target left. AppKit's deltaY
    // is positive downwards, which is the same sense `orbit` above relies on.
    camera.pan(static_cast<float>(-event.deltaX) * scale,
               static_cast<float>(event.deltaY) * scale);
}
- (void)scrollWheel:(NSEvent*)event {
    if (self.renderer == nullptr) {
        return;
    }
    // An array drag spends the wheel on spacing; anything else keeps the zoom.
    if (self.scrollCallback != nullptr && *self.scrollCallback
        && (*self.scrollCallback)(static_cast<float>(event.scrollingDeltaY))) {
        return;
    }
    // Exponential zoom: each notch multiplies the distance, so the step feels
    // the same whether you are 100 or 10 000 elmos out. A linear step would
    // crawl when far away and overshoot when close.
    constexpr float kZoomPerPoint = 0.04f;
    const float factor = std::exp(static_cast<float>(-event.scrollingDeltaY) * kZoomPerPoint);

    // ANCHORED TO THE CURSOR: the point under the pointer stays under the pointer, which is
    // what lets a player dive at the thing they are looking at instead of at the middle of
    // the screen and then hunting for it. The anchor is the cursor ray's intersection with
    // the TARGET'S OWN HEIGHT PLANE rather than the terrain: this view has no heightfield,
    // and at RTS pitches the plane differs from the ground by a correction the next wheel
    // notch re-applies anyway — while a terrain pick would make zoom feel different over a
    // hill than beside it.
    //
    // The arithmetic is the standard anchored-zoom identity: after scaling the distance by
    // `factor`, moving the target to `anchor + (target - anchor) * factor` keeps the
    // anchor's screen position fixed. Zooming OUT (factor > 1) walks the target away from
    // the cursor by the same identity, which is what makes a dive reversible.
    rm::OrbitCamera& camera = self.renderer->camera();
    const NSPoint local = [self convertPoint:event.locationInWindow fromView:nil];
    const rm::Ray ray = rm::screenRay(camera, static_cast<float>(local.x),
                                      static_cast<float>(local.y),
                                      static_cast<float>(self.bounds.size.width),
                                      static_cast<float>(self.bounds.size.height));

    // The APPLIED factor, not the requested one: `zoom` clamps the distance at both ends,
    // and shifting the target by a factor the distance did not actually move by would make
    // the view slide sideways at the zoom limits.
    const float before = camera.distance;
    camera.zoom(factor);
    const float applied = before > 0.0f ? camera.distance / before : 1.0f;

    if (std::abs(ray.direction.y) > 1e-4f) {
        const float t = (camera.target.y - ray.origin.y) / ray.direction.y;
        if (t > 0.0f) {
            const simd_float3 anchor = ray.origin + ray.direction * t;
            camera.target = anchor + (camera.target - anchor) * applied;
        }
    }
}

@end

struct rm::Window::Impl {
    NSWindow* window;                 // owned (ARC)
    RMTerrainView* view;              // owned (ARC), also the window's content view
    CAMetalDisplayLink* displayLink;  // owned (ARC)
    RMDisplayLinkDelegate* delegate;  // owned (ARC)
    std::unique_ptr<rm::Renderer> renderer;
    bool fullscreen = false;

    // The app's hooks. Held here — rather than copied into the ObjC objects —
    // so that installing one after construction takes effect immediately: the
    // view and the delegate hold pointers to these very objects.
    std::function<void(float)> frameCallback;
    std::function<void(const rm::Ray&, rm::MouseButton, rm::MouseModifiers)> clickCallback;
    std::function<void(rm::KeyEvent)> keyCallback;
    std::function<bool(float)> scrollCallback;
    std::function<bool()> leftDragClaim;
    std::set<rm::Key> heldKeys;
    std::optional<std::array<float, 2>> injectedCursor;

    Impl(int width, int height, const char* title, bool startFullscreen)
        : fullscreen{startFullscreen} {
        constexpr NSUInteger style = NSWindowStyleMaskTitled
                                   | NSWindowStyleMaskClosable
                                   | NSWindowStyleMaskMiniaturizable
                                   | NSWindowStyleMaskResizable;
        window = [[NSWindow alloc] initWithContentRect:NSMakeRect(0, 0, width, height)
                                             styleMask:style
                                               backing:NSBackingStoreBuffered
                                                 defer:NO];
        [window setTitle:[NSString stringWithUTF8String:title]];
        [window center];

        view = [[RMTerrainView alloc] initWithFrame:NSMakeRect(0, 0, width, height)];
        [window setContentView:view];
        [window makeFirstResponder:view];
        [window setContentMinSize:NSMakeSize(1280, 720)];

        // Order matters: wantsLayer first, then assign — the reverse creates
        // a layer-hosting view and your layer never displays.
        [view setWantsLayer:YES];
        CAMetalLayer* metalLayer = [CAMetalLayer layer];
        // Match the backing scale or Metal renders at half resolution on
        // Retina and everything is silently blurry.
        [metalLayer setContentsScale:[[window screen] backingScaleFactor]];
        [view setLayer:metalLayer];

        // Redraw during live resize rather than stretching the last frame.
        [view setLayerContentsRedrawPolicy:NSViewLayerContentsRedrawDuringViewResize];

        // The first drawableSize. Without this it stays 0x0 until the first -nextDrawable and
        // the first world frame would render into a stale or empty target.
        [view rmSyncDrawableSize];

        // metal-cpp types are layout-compatible with their ObjC twins by
        // design (Apple's metal-cpp README). __bridge = pointer cast with no
        // ownership change — the layer stays owned by the content view.
        renderer = std::make_unique<rm::Renderer>(
            (__bridge CA::MetalLayer*)metalLayer);
        view.renderer = renderer.get();
        [view rmSyncUiViewport];
        view.clickCallback = &clickCallback;
        view.keyCallback = &keyCallback;
        view.scrollCallback = &scrollCallback;
        view.leftDragClaim = &leftDragClaim;
        view.heldKeys = &heldKeys;
        delegate = [[RMDisplayLinkDelegate alloc] init];
        delegate.renderer = renderer.get();
        delegate.frameCallback = &frameCallback;

        displayLink = [[CAMetalDisplayLink alloc] initWithMetalLayer:metalLayer];
        displayLink.delegate = delegate;
        [displayLink addToRunLoop:[NSRunLoop currentRunLoop]
                          forMode:NSRunLoopCommonModes];
    }

    ~Impl() {
        // Stop callbacks BEFORE the renderer dies — both the delegate and the
        // view hold raw pointers to it, and to the callbacks below, which are
        // destroyed with this object.
        [displayLink invalidate];
        view.renderer = nullptr;
        view.clickCallback = nullptr;
        view.keyCallback = nullptr;
        view.scrollCallback = nullptr;
        view.leftDragClaim = nullptr;
        view.heldKeys = nullptr;
        delegate.frameCallback = nullptr;
        renderer.reset();
    }
};

namespace rm {

Window::Window(int width, int height, const char* title, bool fullscreen)
    : impl_{std::make_unique<Impl>(width, height, title, fullscreen)}
{}

Window::~Window() = default;
Window::Window(Window&&) noexcept = default;
Window& Window::operator=(Window&&) noexcept = default;

void Window::setTerrain(const TerrainMesh& mesh) {
    impl_->renderer->setTerrain(mesh);
}

void Window::setGroundTexture(const TileAtlas& atlas) {
    impl_->renderer->setGroundTexture(atlas);
}

void Window::beginBenchmark(std::size_t warmupFrames) {
    impl_->renderer->beginBenchmark(warmupFrames);
}

std::size_t Window::recordedFrames() const {
    return impl_->renderer->recordedFrames();
}

bench::FrameRecorder Window::benchmarkSnapshot() const {
    return impl_->renderer->benchmarkSnapshot();
}

void Window::setGroundColourMap(const ColourImage& image) {
    impl_->renderer->setGroundColourMap(image);
}

void Window::setSplat(std::span<const SplatLayer> layers, const dds::Texture& maskA,
                      const dds::Texture& maskB) {
    impl_->renderer->setSplat(layers, maskA, maskB);
}

void Window::setEnvironment(const Renderer::Environment& environment) {
    impl_->renderer->setEnvironment(environment);
}

void Window::setEnvironmentCube(const dds::Texture& cube) {
    impl_->renderer->setEnvironmentCube(cube);
}

void Window::setWater(bool enabled, float levelElmos) {
    impl_->renderer->setWater(enabled, levelElmos);
}

void Window::setProps(std::span<const dds::Texture> textures, std::span<const char> srgb,
                      std::span<const PropBatch> batches) {
    impl_->renderer->setProps(textures, srgb, batches);
}

void Window::setFog(std::span<const std::uint16_t> counts, int squaresX, int squaresZ,
                    float widthElmos, float depthElmos) {
    impl_->renderer->setFog(counts, squaresX, squaresZ, widthElmos, depthElmos);
}

void Window::clearFog() noexcept { impl_->renderer->clearFog(); }

void Window::setUnits(std::span<const dds::Texture> textures, std::span<const char> srgb,
                      std::span<const UnitBatch> batches) {
    impl_->renderer->setUnits(textures, srgb, batches);
}

void Window::setInstances(std::size_t batchIndex, std::span<const UnitInstance> instances,
                          std::span<const BoneTransform> secondaryPoses) {
    impl_->renderer->setInstances(batchIndex, instances, secondaryPoses);
}

void Window::onFrame(std::function<void(float seconds)> callback) {
    impl_->frameCallback = std::move(callback);
}

void Window::onClick(
    std::function<void(const Ray& ray, MouseButton button, MouseModifiers mods)> callback) {
    impl_->clickCallback = std::move(callback);
}

void Window::onKey(std::function<void(KeyEvent event)> callback) {
    impl_->keyCallback = std::move(callback);
}

void Window::onScroll(std::function<bool(float scrollingDeltaY)> callback) {
    impl_->scrollCallback = std::move(callback);
}

void Window::onLeftDragClaim(std::function<bool()> callback) {
    impl_->leftDragClaim = std::move(callback);
}

bool Window::keyHeld(Key key) const { return impl_->heldKeys.contains(key); }

std::array<float, 2> Window::cursor() const {
    if (impl_->injectedCursor) return *impl_->injectedCursor;
    NSWindow* window = impl_->view.window;
    if (window == nil) {
        return {{-1.0f, -1.0f}};  // no window, no cursor: a point that misses every hit test
    }

    // `mouseLocationOutsideOfEventStream` is the current position without an event and without
    // a tracking area — which is the whole reason this can be a poll. It is in WINDOW
    // coordinates, so it goes through the very same conversion a click does.
    //
    // LOGICAL POINTS, not authored HUD space: screenRay consumes these directly and UiViewport
    // converts the same point for hit tests.
    return viewPointIn(impl_->view, window.mouseLocationOutsideOfEventStream);
}

void Window::setCursorStyle(CursorStyle style) {
    if (impl_->view.cursorStyle == style) {
        return;  // the rect already holds it — nothing to invalidate
    }
    impl_->view.cursorStyle = style;
    // Invalidate the rect so AppKit picks the right cursor on entry and on the next
    // update pass, AND push the image directly: a rect change alone only takes
    // effect when the pointer next crosses a boundary, and the armed→disarmed flip
    // has to be visible while the pointer sits still over the map.
    [impl_->view.window invalidateCursorRectsForView:impl_->view];
    NSCursor* cursor = style == CursorStyle::Crosshair
        ? NSCursor.crosshairCursor
        : NSCursor.arrowCursor;
    [cursor set];
}

void Window::setReflections(bool enabled) {
    impl_->renderer->setReflections(enabled);
}

bool Window::reflectionsEnabled() const {
    return impl_->renderer->reflectionsEnabled();
}

void Window::setRefraction(bool enabled) {
    impl_->renderer->setRefraction(enabled);
}

bool Window::refractionEnabled() const {
    return impl_->renderer->refractionEnabled();
}

void Window::setBloom(bool enabled) {
    impl_->renderer->setBloom(enabled);
}

bool Window::bloomEnabled() const {
    return impl_->renderer->bloomEnabled();
}

void Window::setSsao(bool enabled) {
    impl_->renderer->setSsao(enabled);
}

bool Window::ssaoEnabled() const {
    return impl_->renderer->ssaoEnabled();
}

void Window::setPropsVisible(bool visible) {
    impl_->renderer->setPropsVisible(visible);
}

bool Window::propsVisible() const {
    return impl_->renderer->propsVisible();
}

void Window::setStratumNormals(bool enabled) {
    impl_->renderer->setStratumNormals(enabled);
}

bool Window::stratumNormalsEnabled() const {
    return impl_->renderer->stratumNormalsEnabled();
}

void Window::setShields(std::span<const ShieldInstance> shields) {
    impl_->renderer->setShields(shields);
}

void Window::setGroundDecals(std::span<const DecalVertex> vertices) {
    impl_->renderer->setGroundDecals(vertices);
}

void Window::setConstructions(std::span<const Renderer::ConstructionDraw> sites) noexcept {
    impl_->renderer->setConstructions(sites);
}

void Window::setConstructionTime(float seconds) noexcept {
    impl_->renderer->setConstructionTime(seconds);
}

bool Window::leftMouseHeld() const { return [impl_->view leftDown]; }

std::array<float, 2> Window::dragOrigin() const { return [impl_->view leftDownAtPoint]; }

bool Window::shiftHeldNow() const {
    return ([NSEvent modifierFlags] & NSEventModifierFlagShift) != 0;
}
bool Window::controlHeldNow() const {
    return ([NSEvent modifierFlags] & NSEventModifierFlagControl) != 0;
}

void Window::setGhost(std::size_t batch, const UnitInstance& instance,
                      std::array<float, 4> tint) {
    impl_->renderer->setGhost(batch, instance, tint);
}

void Window::clearGhost() noexcept { impl_->renderer->clearGhost(); }

void Window::setGhosts(std::span<const Renderer::GhostDraw> ghosts) {
    impl_->renderer->setGhosts(ghosts);
}

void Window::setBuildGrid(bool enabled) noexcept { impl_->renderer->setBuildGrid(enabled); }

void Window::setSelection(std::span<const SelectionEntry> selected) {
    impl_->renderer->setSelection(selected);
}

void Window::setParticles(std::span<const Particle> particles) {
    impl_->renderer->setParticles(particles);
}

void Window::focusOn(std::array<float, 3> target, float distance) {
    impl_->renderer->focusOn(target, distance);
}

OrbitCamera& Window::camera() { return impl_->renderer->camera(); }

unsigned int Window::width() const {
    return static_cast<unsigned int>(std::max(1.0, impl_->view.bounds.size.width));
}

unsigned int Window::height() const {
    return static_cast<unsigned int>(std::max(1.0, impl_->view.bounds.size.height));
}

void Window::setUserHudScale(float scale) {
    impl_->view.userHudScale =
        std::clamp(scale, rm::ui::kMinUserHudScale, rm::ui::kMaxUserHudScale);
    [impl_->view rmSyncUiViewport];
}

float Window::userHudScale() const noexcept { return impl_->view.userHudScale; }

ui::UiViewport Window::uiViewport() const { return [impl_->view rmUiViewport]; }

text::Font Window::labelFont() const { return impl_->renderer->labelFont(); }

text::Font Window::readoutFont() const { return impl_->renderer->readoutFont(); }

void Window::setWaterWaveTexture(const dds::Texture& normal) {
    impl_->renderer->setWaterWaveTexture(normal);
}

void Window::setWaterRampTexture(const dds::Texture& ramp) {
    impl_->renderer->setWaterRampTexture(ramp);
}

void Window::setMinimapImage(const dds::Texture& image) {
    impl_->renderer->setMinimapImage(image);
}

void Window::setMinimapRect(float x, float y, float width, float height) noexcept {
    impl_->renderer->setMinimapRect(x, y, width, height);
}

void Window::setWeaponMaterials(std::span<const WeaponMaterial> materials) {
    impl_->renderer->setWeaponMaterials(materials);
}

void Window::setIconAtlas(const dds::Texture& atlas) {
    impl_->renderer->setIconAtlas(atlas);
}

void Window::setHud(const ui::Geometry& geometry) {
    impl_->renderer->setHud(geometry);
}

void Window::setUiEffects(ui::EffectsLevel level) {
    impl_->renderer->setUiEffects(level);
}

void Window::show(bool inputAcceptance) {
    // Do not request keyboard focus only to relinquish it at the first
    // acceptance tick. orderFrontRegardless displays a non-key window.
    if (!inputAcceptance) [impl_->window makeKeyAndOrderFront:nil];
    if (inputAcceptance) {
        // WindowServer input must not interleave with the scripted sequence. Explicit
        // NSEvents still pass through sendEvent and the ordinary responder handlers.
        [impl_->window setIgnoresMouseEvents:YES];
        [impl_->window setLevel:NSFloatingWindowLevel];
        [impl_->window orderFrontRegardless];
    }
    if (impl_->fullscreen) {
        [impl_->window toggleFullScreen:nil];
    }
}

void Window::sendMouseClick(float pointX, float pointY, MouseButton button, bool shift) {
    impl_->injectedCursor.reset();
    const NSPoint local = NSMakePoint(pointX, impl_->view.bounds.size.height - pointY);
    const NSPoint point = [impl_->view convertPoint:local toView:nil];
    const NSEventModifierFlags flags = shift ? NSEventModifierFlagShift : 0;
    const bool left = button == MouseButton::Left;
    // NSWindow otherwise drops left clicks when another app has focus. Permit only this
    // synchronous injected pair through acceptsFirstMouse; hardware clicks retain the
    // normal activation behavior and the test need not repeatedly steal desktop focus.
    impl_->view.injectingMouseClick = YES;
    for (const NSEventType type : {left ? NSEventTypeLeftMouseDown : NSEventTypeRightMouseDown,
                                  left ? NSEventTypeLeftMouseUp : NSEventTypeRightMouseUp}) {
        NSEvent* event = [NSEvent mouseEventWithType:type location:point modifierFlags:flags
            timestamp:NSProcessInfo.processInfo.systemUptime windowNumber:impl_->window.windowNumber
            context:nil eventNumber:0 clickCount:1 pressure:1.0];
        [impl_->window sendEvent:event];
    }
    impl_->view.injectingMouseClick = NO;
}

void Window::sendMouseDrag(float pointX, float pointY, bool release, bool shift) {
    const bool held = leftMouseHeld();
    const NSPoint point = [impl_->view convertPoint:
        NSMakePoint(pointX, impl_->view.bounds.size.height - pointY) toView:nil];
    NSEvent* event = [NSEvent mouseEventWithType:
        release ? NSEventTypeLeftMouseUp : held ? NSEventTypeLeftMouseDragged : NSEventTypeLeftMouseDown
        location:point modifierFlags:shift ? NSEventModifierFlagShift : 0
        timestamp:NSProcessInfo.processInfo.systemUptime windowNumber:impl_->window.windowNumber
        context:nil eventNumber:0 clickCount:1 pressure:1.0];
    if (held && !release && impl_->injectedCursor) {
        CGEventRef raw = CGEventCreateCopy(event.CGEvent);
        CGEventSetDoubleValueField(raw, kCGMouseEventDeltaX, pointX - (*impl_->injectedCursor)[0]);
        CGEventSetDoubleValueField(raw, kCGMouseEventDeltaY, pointY - (*impl_->injectedCursor)[1]);
        event = [NSEvent eventWithCGEvent:raw];
        CFRelease(raw);
    }
    impl_->injectedCursor = {{pointX, pointY}};
    impl_->view.injectingMouseClick = YES;
    [impl_->window sendEvent:event];
    impl_->view.injectingMouseClick = NO;
}

void Window::sendScroll(float points) {
    CGEventRef raw = CGEventCreateScrollWheelEvent(nullptr, kCGScrollEventUnitPixel, 1,
                                                  static_cast<int32_t>(points));
    [impl_->view scrollWheel:[NSEvent eventWithCGEvent:raw]];
    CFRelease(raw);
}

void Window::sendKey(char character, unsigned short keyCode, KeyModifiers modifiers) {
    NSEventModifierFlags flags = 0;
    if (modifiers.shift) flags |= NSEventModifierFlagShift;
    if (modifiers.control) flags |= NSEventModifierFlagControl;
    if (modifiers.command) flags |= NSEventModifierFlagCommand;
    if (modifiers.option) flags |= NSEventModifierFlagOption;
    NSString* text = [NSString stringWithFormat:@"%c", character];
    for (const auto type : {NSEventTypeKeyDown, NSEventTypeKeyUp}) {
        NSEvent* event = [NSEvent keyEventWithType:type location:NSZeroPoint modifierFlags:flags
            timestamp:NSProcessInfo.processInfo.systemUptime windowNumber:impl_->window.windowNumber
            context:nil characters:text charactersIgnoringModifiers:text
            isARepeat:NO keyCode:keyCode];
        [impl_->window sendEvent:event];
    }
}

void Window::setSimulatedBacking(float scale) {
    impl_->view.simulatedBacking = scale;
    [impl_->view viewDidChangeBackingProperties];
}

Renderer::CapturedImage Window::capture() {
    const auto viewport = uiViewport();
    return impl_->renderer->renderToImage(
        static_cast<unsigned int>(std::lround(viewport.logicalExtent.width * viewport.backingScale)),
        static_cast<unsigned int>(std::lround(viewport.logicalExtent.height * viewport.backingScale)));
}

void Window::stop() {
    // Impl owns the single invalidate. CAMetalDisplayLink's second invalidate crashes in
    // CAMetalLayerSetMetalLinkToken; stopping the run loop leaves destruction safe.
    [NSApp stop:nil];
    // A timer can stop an app while AppKit is waiting for its next event. Wake that wait so
    // unattended acceptance returns without needing a physical mouse or keyboard event.
    [NSApp postEvent:[NSEvent otherEventWithType:NSEventTypeApplicationDefined
        location:NSZeroPoint modifierFlags:0 timestamp:0 windowNumber:0 context:nil
        subtype:0 data1:0 data2:0] atStart:NO];
}

} // namespace rm
