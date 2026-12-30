// SPDX-License-Identifier: BSD-2-Clause-Patent
// 一键切换安卓 — OPD2513 macOS -> Android 16 (LUN4 boot_a / Slot _a) 自动分区与 SHA-256 校验切换工具
#import <Cocoa/Cocoa.h>
#include <math.h>

@interface SwitchGlowBar : NSView
@property (nonatomic, assign) double progress;
@property (nonatomic, strong) NSColor *startColor;
@property (nonatomic, strong) NSColor *endColor;
@end

@implementation SwitchGlowBar
- (instancetype)initWithFrame:(NSRect)f {
    if ((self = [super initWithFrame:f])) {
        _startColor = [NSColor systemGreenColor];
        _endColor = [NSColor systemCyanColor];
    }
    return self;
}
- (void)setProgress:(double)progress {
    _progress = fmax(0.0, fmin(1.0, progress));
    [self setNeedsDisplay:YES];
}
- (void)drawRect:(NSRect)dirtyRect {
    (void)dirtyRect;
    NSRect b = self.bounds;
    CGFloat r = b.size.height * 0.5;
    [[[NSColor labelColor] colorWithAlphaComponent:0.12] setFill];
    [[NSBezierPath bezierPathWithRoundedRect:b xRadius:r yRadius:r] fill];
    if (_progress > 0.005) {
        CGFloat fw = fmax(b.size.height, b.size.width * _progress);
        NSBezierPath *fill = [NSBezierPath bezierPathWithRoundedRect:NSMakeRect(0, 0, fw, b.size.height) xRadius:r yRadius:r];
        NSGradient *g = [[NSGradient alloc] initWithStartingColor:self.startColor endingColor:self.endColor];
        [g drawInBezierPath:fill angle:0.0];
    }
}
@end

@interface SwitchActionButton : NSControl
@property (nonatomic, copy) NSString *title;
@property (nonatomic, assign) BOOL primary;
@property (nonatomic, assign) BOOL dimmed;
@property (nonatomic, assign) BOOL hovered;
@property (nonatomic, assign) BOOL pressed;
@end

@implementation SwitchActionButton
- (void)updateTrackingAreas {
    [super updateTrackingAreas];
    for (NSTrackingArea *ta in self.trackingAreas) [self removeTrackingArea:ta];
    [self addTrackingArea:[[NSTrackingArea alloc] initWithRect:self.bounds
                                                       options:(NSTrackingMouseEnteredAndExited | NSTrackingActiveAlways)
                                                         owner:self userInfo:nil]];
}
- (void)mouseEntered:(NSEvent *)e { (void)e; self.hovered = YES; [self setNeedsDisplay:YES]; }
- (void)mouseExited:(NSEvent *)e  { (void)e; self.hovered = NO; self.pressed = NO; [self setNeedsDisplay:YES]; }
- (void)mouseDown:(NSEvent *)e    { (void)e; if (self.dimmed) return; self.pressed = YES; [self setNeedsDisplay:YES]; }
- (void)mouseUp:(NSEvent *)e {
    BOOL was = self.pressed; self.pressed = NO; [self setNeedsDisplay:YES];
    if (self.dimmed) return;
    NSPoint pt = [self convertPoint:e.locationInWindow fromView:nil];
    if (was && NSPointInRect(pt, self.bounds) && self.target && self.action) {
        [NSApp sendAction:self.action to:self.target from:self];
    }
}
- (void)setDimmed:(BOOL)dimmed { _dimmed = dimmed; [self setNeedsDisplay:YES]; }
- (void)setTitle:(NSString *)title { _title = [title copy]; [self setNeedsDisplay:YES]; }
- (void)drawRect:(NSRect)dirtyRect {
    (void)dirtyRect;
    NSRect b = NSInsetRect(self.bounds, 0.5, 0.5);
    NSBezierPath *p = [NSBezierPath bezierPathWithRoundedRect:b xRadius:10 yRadius:10];
    if (self.primary && !self.dimmed) {
        CGFloat a = self.pressed ? 0.98 : (self.hovered ? 0.92 : 0.84);
        NSGradient *g = [[NSGradient alloc] initWithStartingColor:[NSColor colorWithSRGBRed:0.16 green:0.80 blue:0.46 alpha:a]
                                                      endingColor:[NSColor colorWithSRGBRed:0.06 green:0.64 blue:0.52 alpha:a]];
        [g drawInBezierPath:p angle:-30.0];
        [[[NSColor whiteColor] colorWithAlphaComponent:0.25] setStroke];
        p.lineWidth = 0.9; [p stroke];
    } else {
        CGFloat a = self.dimmed ? 0.06 : (self.pressed ? 0.22 : (self.hovered ? 0.16 : 0.11));
        [[[NSColor labelColor] colorWithAlphaComponent:a] setFill];
        [p fill];
        [[[NSColor whiteColor] colorWithAlphaComponent:0.14] setStroke];
        p.lineWidth = 0.8; [p stroke];
    }
    NSColor *tc = (self.primary && !self.dimmed) ? [NSColor whiteColor] : (self.dimmed ? [NSColor tertiaryLabelColor] : [NSColor labelColor]);
    NSDictionary *attr = @{
        NSFontAttributeName: [NSFont systemFontOfSize:13 weight:self.primary ? NSFontWeightBold : NSFontWeightSemibold],
        NSForegroundColorAttributeName: tc
    };
    NSSize sz = [self.title sizeWithAttributes:attr];
    [self.title drawAtPoint:NSMakePoint(NSMidX(b) - sz.width * 0.5, NSMidY(b) - sz.height * 0.5 + 0.5) withAttributes:attr];
}
@end

@interface PadSwitchDelegate : NSObject <NSApplicationDelegate, NSWindowDelegate>
@property (strong) NSWindow *window;
@property (strong) NSTextField *devVal;
@property (strong) NSTextField *imgVal;
@property (strong) NSTextField *shaVal;
@property (strong) NSTextField *partVal;
@property (strong) NSTextField *statusLine;
@property (strong) SwitchGlowBar *progressBar;
@property (strong) SwitchActionButton *recheckBtn;
@property (strong) SwitchActionButton *switchBtn;
@property (assign) BOOL verifiedReady;
@property (assign) BOOL partAlreadyAndroid;
@property (assign) BOOL busy;
@property (copy)   NSString *expectedSha;
@end

@implementation PadSwitchDelegate

- (NSTextField *)makeLabel:(NSString *)text font:(NSFont *)font color:(NSColor *)color frame:(NSRect)frame {
    NSTextField *tf = [[NSTextField alloc] initWithFrame:frame];
    tf.stringValue = text; tf.font = font; tf.textColor = color ?: [NSColor labelColor];
    tf.bezeled = NO; tf.drawsBackground = NO; tf.editable = NO; tf.selectable = NO;
    tf.lineBreakMode = NSLineBreakByTruncatingMiddle;
    return tf;
}

- (NSView *)makeGlassCard:(NSRect)frame {
    NSBox *box = [[NSBox alloc] initWithFrame:frame];
    box.boxType = NSBoxCustom; box.cornerRadius = 14.0; box.borderWidth = 0.8;
    box.borderColor = [[NSColor whiteColor] colorWithAlphaComponent:0.14];
    box.fillColor = [[NSColor controlBackgroundColor] colorWithAlphaComponent:0.46];
    box.titlePosition = NSNoTitle;
    return box;
}

- (void)applicationDidFinishLaunching:(NSNotification *)note {
    (void)note;
    [NSApp setActivationPolicy:NSApplicationActivationPolicyRegular];
    NSString *iconPath = [[NSBundle mainBundle] pathForResource:@"AppIcon" ofType:@"icns"];
    NSImage *appImg = iconPath ? [[NSImage alloc] initWithContentsOfFile:iconPath] : nil;
    if (appImg) [NSApp setApplicationIconImage:appImg];

    NSMenu *mainMenu = [[NSMenu alloc] init];
    NSMenuItem *appItem = [[NSMenuItem alloc] init];
    NSMenu *appMenu = [[NSMenu alloc] initWithTitle:@"一键切换安卓"];
    [appMenu addItemWithTitle:@"退出一键切换安卓" action:@selector(terminate:) keyEquivalent:@"q"];
    appItem.submenu = appMenu;
    [mainMenu addItem:appItem];
    NSApp.mainMenu = mainMenu;

    NSRect wf = NSMakeRect(0, 0, 520, 412);
    self.window = [[NSWindow alloc] initWithContentRect:wf
                                              styleMask:(NSWindowStyleMaskTitled | NSWindowStyleMaskClosable |
                                                         NSWindowStyleMaskMiniaturizable | NSWindowStyleMaskFullSizeContentView)
                                                backing:NSBackingStoreBuffered defer:NO];
    self.window.title = @"一键切换安卓";
    self.window.titleVisibility = NSWindowTitleHidden;
    self.window.titlebarAppearsTransparent = YES;
    self.window.movableByWindowBackground = YES;
    self.window.delegate = self;
    [self.window center];

    NSVisualEffectView *root = [[NSVisualEffectView alloc] initWithFrame:wf];
    root.material = NSVisualEffectMaterialHUDWindow;
    root.blendingMode = NSVisualEffectBlendingModeBehindWindow;
    root.state = NSVisualEffectStateActive;
    self.window.contentView = root;

    // Header
    NSImageView *iv = [[NSImageView alloc] initWithFrame:NSMakeRect(24, wf.size.height - 92, 54, 54)];
    iv.imageScaling = NSImageScaleProportionallyUpOrDown;
    if (appImg) iv.image = appImg;
    [root addSubview:iv];

    [root addSubview:[self makeLabel:@"一键切换至 Android 16"
                                font:[NSFont systemFontOfSize:20 weight:NSFontWeightBold]
                               color:[NSColor labelColor]
                               frame:NSMakeRect(88, wf.size.height - 64, 380, 26)]];
    [root addSubview:[self makeLabel:@"OPD2513 · LUN4 boot_a (Slot _a) 自动分区校验与 SHA-256 验证"
                                font:[NSFont systemFontOfSize:12 weight:NSFontWeightMedium]
                               color:[NSColor secondaryLabelColor]
                               frame:NSMakeRect(88, wf.size.height - 86, 400, 18)]];

    // Verification Card
    NSView *card = [self makeGlassCard:NSMakeRect(24, 128, wf.size.width - 48, 178)];
    [root addSubview:card];
    CGFloat cw = card.bounds.size.width;

    [card addSubview:[self makeLabel:@"切换前安全校验清单（绝不触碰 sda 数据分区）"
                                font:[NSFont systemFontOfSize:12 weight:NSFontWeightSemibold]
                               color:[NSColor secondaryLabelColor]
                               frame:NSMakeRect(16, 148, cw - 32, 16)]];

    NSArray<NSString *> *keys = @[@"内核分区设备", @"Android 引导镜像", @"源镜像 SHA-256", @"当前 boot_a 分区 (Slot _a)"];
    NSMutableArray<NSTextField *> *vals = [NSMutableArray arrayWithCapacity:4];
    for (int i = 0; i < 4; ++i) {
        CGFloat y = 114.0 - i * 32.0;
        [card addSubview:[self makeLabel:keys[i]
                                    font:[NSFont systemFontOfSize:12.5 weight:NSFontWeightMedium]
                                   color:[NSColor secondaryLabelColor]
                                   frame:NSMakeRect(16, y, 118, 18)]];
        NSTextField *vf = [self makeLabel:@"检测中..."
                                     font:[NSFont monospacedDigitSystemFontOfSize:12 weight:NSFontWeightSemibold]
                                    color:[NSColor labelColor]
                                    frame:NSMakeRect(138, y, cw - 154, 18)];
        vf.alignment = NSTextAlignmentRight;
        [card addSubview:vf];
        [vals addObject:vf];
    }
    self.devVal  = vals[0];
    self.imgVal  = vals[1];
    self.shaVal  = vals[2];
    self.partVal = vals[3];

    // Progress & Status
    self.statusLine = [self makeLabel:@"正在自动校验分区与 SHA-256..."
                                 font:[NSFont systemFontOfSize:12 weight:NSFontWeightMedium]
                                color:[NSColor secondaryLabelColor]
                                frame:NSMakeRect(26, 94, wf.size.width - 52, 18)];
    [root addSubview:self.statusLine];

    self.progressBar = [[SwitchGlowBar alloc] initWithFrame:NSMakeRect(24, 76, wf.size.width - 48, 8)];
    self.progressBar.progress = 0.15;
    [root addSubview:self.progressBar];

    // Action Buttons
    self.recheckBtn = [[SwitchActionButton alloc] initWithFrame:NSMakeRect(24, 22, 132, 38)];
    self.recheckBtn.title = @"重新校验";
    self.recheckBtn.target = self;
    self.recheckBtn.action = @selector(onRecheck:);
    [root addSubview:self.recheckBtn];

    self.switchBtn = [[SwitchActionButton alloc] initWithFrame:NSMakeRect(168, 22, wf.size.width - 192, 38)];
    self.switchBtn.title = @"校验通过后即可切换";
    self.switchBtn.primary = YES;
    self.switchBtn.dimmed = YES;
    self.switchBtn.target = self;
    self.switchBtn.action = @selector(onSwitchClicked:);
    [root addSubview:self.switchBtn];

    [self.window makeKeyAndOrderFront:nil];
    [NSApp activateIgnoringOtherApps:YES];

    [self runVerification];
}

- (BOOL)applicationShouldTerminateAfterLastWindowClosed:(NSApplication *)sender {
    (void)sender;
    return YES;
}

- (NSString *)runHelperWithArgs:(NSArray<NSString *> *)args exitCode:(int *)outCode {
    NSTask *t = [[NSTask alloc] init];
    t.launchPath = @"/usr/bin/sudo";
    NSMutableArray *all = [NSMutableArray arrayWithObjects:@"-n", @"/usr/local/bin/unixnu-switch-bootb", nil];
    [all addObjectsFromArray:args];
    t.arguments = all;
    NSPipe *pipe = [NSPipe pipe];
    t.standardOutput = pipe;
    t.standardError = pipe;
    @try {
        [t launch];
        NSData *data = [pipe.fileHandleForReading readDataToEndOfFile];
        [t waitUntilExit];
        if (outCode) *outCode = t.terminationStatus;
        return [[NSString alloc] initWithData:data encoding:NSUTF8StringEncoding] ?: @"";
    } @catch (NSException *e) {
        if (outCode) *outCode = -1;
        return e.reason ?: @"launch error";
    }
}

- (void)onRecheck:(id)sender {
    (void)sender;
    if (!self.busy) [self runVerification];
}

- (void)runVerification {
    self.busy = YES;
    self.verifiedReady = NO;
    self.recheckBtn.dimmed = YES;
    self.switchBtn.dimmed = YES;
    self.switchBtn.title = @"正在校验分区与 SHA-256...";
    self.statusLine.stringValue = @"正在读取 /dev/iceland_bootb 与源镜像并计算 SHA-256...";
    self.statusLine.textColor = [NSColor systemCyanColor];
    self.progressBar.progress = 0.35;
    self.devVal.stringValue = @"检测中...";  self.devVal.textColor = [NSColor secondaryLabelColor];
    self.imgVal.stringValue = @"检测中...";  self.imgVal.textColor = [NSColor secondaryLabelColor];
    self.shaVal.stringValue = @"计算中...";  self.shaVal.textColor = [NSColor secondaryLabelColor];
    self.partVal.stringValue = @"读取中..."; self.partVal.textColor = [NSColor secondaryLabelColor];

    dispatch_async(dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0), ^{
        int rc = -1;
        NSString *out = [self runHelperWithArgs:@[@"status"] exitCode:&rc];
        NSMutableDictionary<NSString *, NSString *> *kv = [NSMutableDictionary dictionary];
        for (NSString *line in [out componentsSeparatedByCharactersInSet:[NSCharacterSet newlineCharacterSet]]) {
            NSRange eq = [line rangeOfString:@"="];
            if (eq.location != NSNotFound && eq.location > 0) {
                kv[[line substringToIndex:eq.location]] = [line substringFromIndex:eq.location + 1];
            }
        }
        dispatch_async(dispatch_get_main_queue(), ^{
            self.busy = NO;
            self.recheckBtn.dimmed = NO;
            BOOL devOk = [kv[@"DEV_OK"] isEqualToString:@"1"];
            BOOL imgOk = [kv[@"IMG_OK"] isEqualToString:@"1"];
            BOOL shaOk = [kv[@"SHA_MATCH"] isEqualToString:@"1"];
            BOOL partIsAndroid = [kv[@"PART_IS_ANDROID"] isEqualToString:@"1"];
            NSString *expSha = kv[@"EXP_SHA"] ?: @"";
            NSString *partMagic = kv[@"PART_MAGIC"] ?: @"--";
            long long sz = [kv[@"IMG_SIZE"] longLongValue];
            self.expectedSha = expSha;
            self.partAlreadyAndroid = partIsAndroid;

            if (devOk) {
                self.devVal.stringValue = @"✅ /dev/iceland_bootb (LUN4)";
                self.devVal.textColor = [NSColor systemGreenColor];
            } else {
                self.devVal.stringValue = @"❌ 未检测到 /dev/iceland_bootb";
                self.devVal.textColor = [NSColor systemRedColor];
            }

            if (imgOk && sz > 0) {
                self.imgVal.stringValue = [NSString stringWithFormat:@"✅ %.1f MiB (4K 对齐)", (double)sz / (1024.0 * 1024.0)];
                self.imgVal.textColor = [NSColor systemGreenColor];
            } else {
                self.imgVal.stringValue = @"❌ 缺少或损坏的 Android 镜像";
                self.imgVal.textColor = [NSColor systemRedColor];
            }

            NSString *shortSha = (expSha.length >= 16)
                ? [NSString stringWithFormat:@"%@...%@", [expSha substringToIndex:8], [expSha substringFromIndex:expSha.length - 6]]
                : @"--";
            if (shaOk) {
                self.shaVal.stringValue = [NSString stringWithFormat:@"✅ 匹配 (%@)", shortSha];
                self.shaVal.textColor = [NSColor systemGreenColor];
            } else {
                self.shaVal.stringValue = @"❌ SHA-256 校验不匹配";
                self.shaVal.textColor = [NSColor systemRedColor];
            }

            if (!devOk) {
                self.partVal.stringValue = @"--";
                self.partVal.textColor = [NSColor secondaryLabelColor];
            } else if (partIsAndroid) {
                self.partVal.stringValue = @"✅ 已是原厂 Android (免重复擦写)";
                self.partVal.textColor = [NSColor systemGreenColor];
            } else {
                self.partVal.stringValue = [NSString stringWithFormat:@"🔄 需写回 Android (当前 %@)", partMagic];
                self.partVal.textColor = [NSColor systemCyanColor];
            }

            if (rc == 0 && devOk && imgOk && shaOk) {
                self.verifiedReady = YES;
                self.progressBar.progress = 1.0;
                self.switchBtn.dimmed = NO;
                self.switchBtn.title = partIsAndroid ? @"一键重启进入 Android 16" : @"一键写回校验并切换 Android 16";
                self.statusLine.stringValue = partIsAndroid
                    ? @"全部校验通过：boot_a 已是原厂 Android 镜像，点击即可安全重启进入 Android。"
                    : @"全部校验通过：点击后将自动写入 LUN4 boot_a、全分区回读校验 SHA-256 并重启。";
                self.statusLine.textColor = [NSColor systemGreenColor];
            } else {
                self.verifiedReady = NO;
                self.progressBar.progress = 0.0;
                self.switchBtn.dimmed = YES;
                self.switchBtn.title = @"校验未通过，禁止切换";
                NSString *err = kv[@"ERROR"] ?: (out.length ? [out stringByTrimmingCharactersInSet:[NSCharacterSet whitespaceAndNewlineCharacterSet]] : @"权限或设备检查失败");
                self.statusLine.stringValue = [NSString stringWithFormat:@"❌ 校验失败：%@", err];
                self.statusLine.textColor = [NSColor systemRedColor];
            }
        });
    });
}

- (void)onSwitchClicked:(id)sender {
    (void)sender;
    if (!self.verifiedReady || self.busy) return;

    NSAlert *alert = [[NSAlert alloc] init];
    alert.alertStyle = NSAlertStyleInformational;
    alert.messageText = @"确认立即切换至 Android 16？";
    alert.informativeText = self.partAlreadyAndroid
        ? @"LUN4 boot_a 分区 SHA-256 已与原厂 Android 16 完全一致，确认后将立即安全重启进入 Android。"
        : @"即将自动校验源镜像 SHA-256 -> 写入 LUN4 boot_a -> 回读全分区校验 SHA-256 -> 自动重启进入 Android 16（若校验异常会自动中止且绝不重启）。";
    [alert addButtonWithTitle:@"立即切换并重启"];
    [alert addButtonWithTitle:@"取消"];

    [alert beginSheetModalForWindow:self.window completionHandler:^(NSModalResponse resp) {
        if (resp != NSAlertFirstButtonReturn) return;
        [self executeSwitch];
    }];
}

- (void)executeSwitch {
    self.busy = YES;
    self.recheckBtn.dimmed = YES;
    self.switchBtn.dimmed = YES;
    self.switchBtn.title = @"正在执行校验与切换...";
    self.statusLine.stringValue = self.partAlreadyAndroid
        ? @"正在最终复核 SHA-256 并重启进入 Android 16..."
        : @"正在写入 LUN4 boot_a 并执行回读 SHA-256 校验，请勿断电...";
    self.statusLine.textColor = [NSColor systemOrangeColor];
    self.progressBar.progress = 0.65;

    dispatch_async(dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0), ^{
        int rc = -1;
        NSString *out = [self runHelperWithArgs:@[@"android"] exitCode:&rc];
        dispatch_async(dispatch_get_main_queue(), ^{
            if (rc == 0) {
                self.progressBar.progress = 1.0;
                self.statusLine.stringValue = @"✅ 全分区 SHA-256 校验通过，正在重启进入 Android 16...";
                self.statusLine.textColor = [NSColor systemGreenColor];
            } else {
                self.busy = NO;
                self.recheckBtn.dimmed = NO;
                self.switchBtn.dimmed = NO;
                self.switchBtn.title = @"重试切换";
                self.progressBar.progress = 0.0;
                self.statusLine.stringValue = [NSString stringWithFormat:@"❌ 切换已安全中止（未重启）：%@", [out stringByTrimmingCharactersInSet:[NSCharacterSet whitespaceAndNewlineCharacterSet]]];
                self.statusLine.textColor = [NSColor systemRedColor];
            }
        });
    });
}
@end

int main(int argc, const char *argv[]) {
    (void)argc; (void)argv;
    @autoreleasepool {
        NSApplication *app = [NSApplication sharedApplication];
        PadSwitchDelegate *del = [[PadSwitchDelegate alloc] init];
        app.delegate = del;
        [app run];
    }
    return 0;
}
