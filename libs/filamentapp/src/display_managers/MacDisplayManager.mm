/*
 * Copyright (C) 2026 The Android Open Source Project
 *
 * Licensed under the Apache License, Version 2.0 (the "License");
 * you may not use this file except in compliance with the License.
 * You may obtain a copy of the License at
 *
 *      http://www.apache.org/licenses/LICENSE-2.0
 *
 * Unless required by applicable law or agreed to in writing, software
 * distributed under the License is distributed on an "AS IS" BASIS,
 * WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
 * See the License for the specific language governing permissions and
 * limitations under the License.
 */

#include <filamentapp/MacDisplayManager.h>

#include <utils/debug.h>

#import <AppKit/AppKit.h>
#import <Metal/Metal.h>
#import <QuartzCore/CAMetalLayer.h>


@interface FilamentWindowDelegate : NSObject<NSWindowDelegate>
@property(nonatomic, assign) bool* closeRequested;
@property(nonatomic, assign) CAMetalLayer* layer;
@end

@interface MacApplicationDelegate : NSObject<NSApplicationDelegate>
@property(nonatomic, assign) bool* terminateRequested;
@property(nonatomic, copy) BOOL (^frameBlock)(void);
@end

@implementation MacApplicationDelegate
- (NSApplicationTerminateReply)applicationShouldTerminate:(NSApplication*)sender {
    if (_terminateRequested) *_terminateRequested = true;
    [NSApp stop:nil];
    return NSTerminateCancel;
}
@end

@implementation FilamentWindowDelegate
- (BOOL)windowShouldClose:(NSWindow*)sender {
    if (_closeRequested) *_closeRequested = true;
    [NSApp terminate:nil];
    return YES;
}
- (void)windowDidResize:(NSNotification*)notification {
    NSWindow* window = notification.object;
    CGFloat scale = window.backingScaleFactor;
    NSRect bounds = window.contentView.bounds;
    self.layer.drawableSize = CGSizeMake(bounds.size.width * scale, bounds.size.height * scale);
}
@end

namespace filament::app {

struct MacDisplayManager::WindowInfo {
    NSWindow* window = nil;
    NSView* view = nil;
    CAMetalLayer* layer = nil;
    bool closeRequested = false;
    id delegate = nil;
};

MacDisplayManager::MacDisplayManager(filament::Engine::Backend backend)
        : mBackend(backend), mStartTime(std::chrono::steady_clock::now()) {
    assert_invariant([NSThread isMainThread]);
    @autoreleasepool {
        [NSApplication sharedApplication];
        [NSApp setActivationPolicy:NSApplicationActivationPolicyRegular];
        NSMenu* mainMenu = [[NSMenu alloc] initWithTitle:@"MainMenu"];
        NSMenuItem* appMenuItem = [[NSMenuItem alloc] initWithTitle:@"Application"
                action:nil keyEquivalent:@""];
        [mainMenu addItem:appMenuItem];
        NSMenu* appMenu = [[NSMenu alloc] initWithTitle:@"Application"];
        NSString* appName = [[NSProcessInfo processInfo] processName];
        NSMenuItem* quitItem = [[NSMenuItem alloc] initWithTitle:
                [NSString stringWithFormat:@"Quit %@", appName]
                action:@selector(terminate:) keyEquivalent:@"q"];
        [quitItem setKeyEquivalentModifierMask:NSEventModifierFlagCommand];
        [appMenu addItem:quitItem];
        [mainMenu setSubmenu:appMenu forItem:appMenuItem];
        [NSApp setMainMenu:mainMenu];
        auto* delegate = [MacApplicationDelegate new];
        delegate.terminateRequested = &mTerminateRequested;
        mApplicationDelegate = delegate;
        [NSApp setDelegate:delegate];
        [NSApp finishLaunching];
    }
}

MacDisplayManager::~MacDisplayManager() {
    terminate();
}

void MacDisplayManager::terminate() {
    for (auto const& [handle, info] : mWindows) {
        [info->window close];
        delete info;
    }
    mWindows.clear();
}

WindowHandle MacDisplayManager::createWindow(const char* title, uint32_t w, uint32_t h,
        bool resizable) {
    assert_invariant([NSThread isMainThread]);
    @autoreleasepool {
    NSRect frame = NSMakeRect(0, 0, w, h);
    NSUInteger style = NSWindowStyleMaskTitled | NSWindowStyleMaskClosable |
            NSWindowStyleMaskMiniaturizable;
    if (resizable) {
        style |= NSWindowStyleMaskResizable;
    }

    auto* info = new WindowInfo;
    info->window = [[NSWindow alloc] initWithContentRect:frame
            styleMask:style backing:NSBackingStoreBuffered defer:NO];
    info->view = [[NSView alloc] initWithFrame:frame];
    info->view.wantsLayer = YES;
    info->layer = [CAMetalLayer layer];
    info->layer.device = MTLCreateSystemDefaultDevice();
    info->layer.pixelFormat = MTLPixelFormatBGRA8Unorm;
    info->view.layer = info->layer;
    info->window.contentView = info->view;
    auto* delegate = [FilamentWindowDelegate new];
    delegate.closeRequested = &info->closeRequested;
    delegate.layer = info->layer;
    info->delegate = delegate;
    info->window.delegate = delegate;
    info->window.title = [NSString stringWithUTF8String:title ? title : ""];
    [info->window center];
    [info->window makeKeyAndOrderFront:nil];
    [NSApp activateIgnoringOtherApps:YES];
    if (!info->window.isVisible || info->window.windowNumber == 0) {
        [info->window orderFrontRegardless];
    }
    updateDrawableSize(*info);
    void* handle = (__bridge void*) info->window;
    mWindows.emplace(handle, info);
    return handle;
    }
}

void MacDisplayManager::destroyWindow(WindowHandle window) {
    auto it = mWindows.find(window);
    if (it == mWindows.end()) return;
    [it->second->window close];
    delete it->second;
    mWindows.erase(it);
}

void* MacDisplayManager::getNativeWindow(WindowHandle window) const {
    auto it = mWindows.find(window);
    return it == mWindows.end() ? nullptr : (__bridge void*) it->second->layer;
}

void MacDisplayManager::setWindowTitle(WindowHandle window, const char* title) {
    auto it = mWindows.find(window);
    if (it != mWindows.end()) {
        it->second->window.title = [NSString stringWithUTF8String:title ? title : ""];
    }
}

void MacDisplayManager::getWindowSize(WindowHandle window, uint32_t* w, uint32_t* h) const {
    auto it = mWindows.find(window);
    if (it == mWindows.end()) {
        if (w) *w = 0;
        if (h) *h = 0;
        return;
    }
    NSRect bounds = it->second->view.bounds;
    if (w) *w = static_cast<uint32_t>(bounds.size.width);
    if (h) *h = static_cast<uint32_t>(bounds.size.height);
}

void MacDisplayManager::updateDrawableSize(WindowInfo& info) const {
    NSRect bounds = info.view.bounds;
    CGFloat scale = info.window.backingScaleFactor;
    info.layer.drawableSize = CGSizeMake(bounds.size.width * scale, bounds.size.height * scale);
}

void MacDisplayManager::getDrawableSize(WindowHandle window, uint32_t* w, uint32_t* h) const {
    auto it = mWindows.find(window);
    if (it == mWindows.end()) {
        if (w) *w = 0;
        if (h) *h = 0;
        return;
    }
    CGSize size = it->second->layer.drawableSize;
    if (w) *w = static_cast<uint32_t>(size.width);
    if (h) *h = static_cast<uint32_t>(size.height);
}

uint32_t MacDisplayManager::getMouseState(int* x, int* y) const {
    if (x) *x = mMouseX;
    if (y) *y = mMouseY;
    return mMouseButtons;
}

bool MacDisplayManager::isWindowFocused(WindowHandle window) const {
    auto it = mWindows.find(window);
    return it != mWindows.end() && it->second->window.isKeyWindow;
}

AppKey MacDisplayManager::mapKey(unsigned short code) {
    switch (code) {
        case 53: return AppKey::ESCAPE;
        case 36: return AppKey::ENTER;
        case 48: return AppKey::TAB;
        case 51: return AppKey::BACKSPACE;
        case 117: return AppKey::DEL;
        case 123: return AppKey::LEFT;
        case 124: return AppKey::RIGHT;
        case 125: return AppKey::DOWN;
        case 126: return AppKey::UP;
        case 115: return AppKey::HOME;
        case 119: return AppKey::END;
        case 116: return AppKey::PAGE_UP;
        case 121: return AppKey::PAGE_DOWN;
        default: return AppKey::UNKNOWN;
    }
}

void MacDisplayManager::pollEvents(std::vector<AppEvent>& events) {
    @autoreleasepool {
    [NSApp updateWindows];
    if (mTerminateRequested) {
        mTerminateRequested = false;
        AppEvent quit{};
        quit.type = AppEvent::Type::QUIT;
        events.push_back(quit);
    }
    for (;;) {
        NSEvent* event = [NSApp nextEventMatchingMask:NSEventMaskAny
                untilDate:[NSDate distantPast] inMode:NSDefaultRunLoopMode dequeue:YES];
        if (!event) break;
        AppEvent appEvent{};
        appEvent.windowId = (__bridge void*) event.window;
        switch (event.type) {
            case NSEventTypeKeyDown:
            case NSEventTypeKeyUp:
                appEvent.type = event.type == NSEventTypeKeyDown
                        ? AppEvent::Type::KEYDOWN : AppEvent::Type::KEYUP;
                appEvent.key.code = mapKey(event.keyCode);
                appEvent.key.modifiers = static_cast<uint16_t>(event.modifierFlags);
                if (event.type == NSEventTypeKeyDown &&
                        (event.modifierFlags & NSEventModifierFlagCommand) &&
                        event.keyCode == 12) {
                    appEvent.type = AppEvent::Type::QUIT;
                }
                if (event.type == NSEventTypeKeyDown && event.characters.length > 0) {
                    appEvent.type = AppEvent::Type::TEXTINPUT;
                    NSString* text = event.characters;
                    NSUInteger length = MIN(text.length, sizeof(appEvent.text.text) - 1);
                    [text getCString:appEvent.text.text
                           maxLength:sizeof(appEvent.text.text)
                            encoding:NSUTF8StringEncoding];
                    appEvent.text.text[length] = '\0';
                }
                break;
            case NSEventTypeMouseMoved:
            case NSEventTypeLeftMouseDragged:
            case NSEventTypeRightMouseDragged:
            case NSEventTypeOtherMouseDragged:
                appEvent.type = AppEvent::Type::MOUSE_MOVE;
                appEvent.mouseMove.x = event.locationInWindow.x;
                appEvent.mouseMove.y = event.locationInWindow.y;
                mMouseX = appEvent.mouseMove.x;
                mMouseY = appEvent.mouseMove.y;
                break;
            case NSEventTypeLeftMouseDown:
            case NSEventTypeRightMouseDown:
            case NSEventTypeOtherMouseDown:
            case NSEventTypeLeftMouseUp:
            case NSEventTypeRightMouseUp:
            case NSEventTypeOtherMouseUp: {
                bool down = event.type == NSEventTypeLeftMouseDown ||
                        event.type == NSEventTypeRightMouseDown ||
                        event.type == NSEventTypeOtherMouseDown;
                appEvent.type = down ? AppEvent::Type::MOUSE_BUTTON_DOWN
                                     : AppEvent::Type::MOUSE_BUTTON_UP;
                appEvent.mouseButton.button = event.buttonNumber + 1;
                appEvent.mouseButton.x = event.locationInWindow.x;
                appEvent.mouseButton.y = event.locationInWindow.y;
                mMouseX = appEvent.mouseButton.x;
                mMouseY = appEvent.mouseButton.y;
                appSetMouseButton(mMouseButtons, appEvent.mouseButton.button, down);
                break;
            }
            case NSEventTypeScrollWheel:
                appEvent.type = AppEvent::Type::MOUSE_WHEEL;
                appEvent.mouseWheel.delta = event.scrollingDeltaY;
                break;
            default:
                [NSApp sendEvent:event];
                continue;
        }
        auto it = mWindows.find(appEvent.windowId);
        if (it != mWindows.end() && it->second->closeRequested) {
            appEvent.type = AppEvent::Type::QUIT;
            it->second->closeRequested = false;
        }
        events.push_back(appEvent);
    }
    }
}

void MacDisplayManager::onWindowResized(WindowHandle window) {
    auto it = mWindows.find(window);
    if (it != mWindows.end()) updateDrawableSize(*it->second);
}

double MacDisplayManager::getTime() const {
    return std::chrono::duration<double>(std::chrono::steady_clock::now() - mStartTime).count();
}

void MacDisplayManager::runFrameLoop(FrameFn frame) {
    assert_invariant([NSThread isMainThread]);
    __block FrameFn callback = std::move(frame);
    auto* delegate = (MacApplicationDelegate*) mApplicationDelegate;
    delegate.frameBlock = ^{
        bool finished = callback();
        if (finished) {
            [NSApp stop:nil];
        }
        return finished;
    };
    NSTimer* timer = [NSTimer timerWithTimeInterval:1.0 / 60.0
            repeats:YES block:^(NSTimer*) {
                delegate.frameBlock();
            }];
    [[NSRunLoop mainRunLoop] addTimer:timer forMode:NSRunLoopCommonModes];
    [NSApp run];
    [timer invalidate];
    delegate.frameBlock = nil;
}

} // namespace filament::app
