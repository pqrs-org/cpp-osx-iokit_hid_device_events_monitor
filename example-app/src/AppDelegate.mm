#import "AppDelegate.h"
#include "monitoring_session.hpp"
#include <IOKit/hidsystem/IOHIDLib.h>
#include <pqrs/osx/autorelease_pool.hpp>
#include <pqrs/osx/iokit_service_monitor.hpp>

@interface AppDelegate ()
@property(strong) NSWindow* window;
@property(strong) NSView* permissionView;
@property(strong) NSView* monitoringView;
@property(strong) NSButton* requestAccessButton;
@property(strong) NSButton* privacySettingsButton;
@property(strong) NSTextField* permissionLabel;
@property(strong) NSTextField* statusLabel;
@property(strong) NSButton* startButton;
@property(strong) NSButton* valuesCheckbox;
@property(strong) NSButton* reportsCheckbox;
@property(strong) NSTextView* logView;
@property(strong) NSTimer* logRefreshTimer;
@property(strong) NSTimer* permissionRefreshTimer;
@end

@implementation AppDelegate {
  std::shared_ptr<hid_monitor_example::event_log> log_;
  std::unique_ptr<hid_monitor_example::monitoring_session> session_;
  BOOL permissionStateKnown_;
  BOOL permissionGranted_;
  NSRect expandedWindowFrame_;
}

- (void)applicationDidFinishLaunching:(NSNotification*)notification {
  (void)notification;
  log_ = std::make_shared<hid_monitor_example::event_log>();
  pqrs::dispatcher::extra::initialize_shared_dispatcher(pqrs::osx::autorelease_pool::execute_with_autorelease_pool);
  pqrs::osx::iokit_hid_device_events_monitor::initialize_shared_run_loop_thread(pqrs::cf::run_loop_thread::failure_policy::abort);
  pqrs::osx::iokit_service_monitor::initialize_shared_run_loop_thread(pqrs::cf::run_loop_thread::failure_policy::abort);
  [self buildWindow];
  [self refreshPermission];
  [self refreshLog];
  __weak AppDelegate* weakSelf = self;
  // Batch input at about 30 Hz without delaying display during UI tracking.
  self.logRefreshTimer = [NSTimer timerWithTimeInterval:1.0 / 30.0
                                                repeats:YES
                                                  block:^(NSTimer*) {
                                                    [weakSelf refreshLog];
                                                  }];
  [NSRunLoop.mainRunLoop addTimer:self.logRefreshTimer forMode:NSRunLoopCommonModes];
  // Privacy status changes much less frequently than HID input arrives.
  self.permissionRefreshTimer = [NSTimer scheduledTimerWithTimeInterval:1.0
                                                                repeats:YES
                                                                  block:^(NSTimer*) {
                                                                    [weakSelf refreshPermission];
                                                                  }];
  // Validate app startup and orderly runtime shutdown without reading devices
  // or requesting privacy permission. Used by the example's smoke check.
  if ([NSProcessInfo.processInfo.arguments containsObject:@"--smoke-test"]) {
    dispatch_after(dispatch_time(DISPATCH_TIME_NOW,
                                 NSEC_PER_SEC),
                   dispatch_get_main_queue(),
                   ^{
                     AppDelegate* delegate = weakSelf;
                     [delegate applyPermissionGranted:NO];
                     if (!delegate.window.visible || !delegate.monitoringView.hidden ||
                         delegate.requestAccessButton.hidden || delegate.privacySettingsButton.hidden ||
                         (delegate.window.styleMask & NSWindowStyleMaskResizable) ||
                         NSHeight(delegate.window.contentView.bounds) != 110) {
                       std::abort();
                     }
                     [delegate applyPermissionGranted:YES];
                     if (delegate.monitoringView.hidden || !delegate.requestAccessButton.hidden || !delegate.privacySettingsButton.hidden ||
                         !(delegate.window.styleMask & NSWindowStyleMaskResizable) ||
                         NSHeight(delegate.window.contentView.bounds) < 400 ||
                         ![delegate.startButton.title isEqualToString:@"Start"]) {
                       std::abort();
                     }
                     [delegate applyPermissionGranted:NO];
                     if (!delegate.monitoringView.hidden || delegate.requestAccessButton.hidden || delegate.privacySettingsButton.hidden ||
                         NSHeight(delegate.window.contentView.bounds) != 110) {
                       std::abort();
                     }
                     [delegate refreshPermission];
                     [NSApp terminate:nil];
                   });
  }
}

- (void)toggleMonitoring:(id)sender {
  (void)sender;
  if (!session_ && !permissionGranted_) {
    return;
  }
  if (session_) {
    session_.reset();
    log_->append("Monitoring stopped; native cleanup completed.");
    self.startButton.title = @"Start";
    self.statusLabel.stringValue = @"Stopped";
    self.valuesCheckbox.enabled = YES;
    self.reportsCheckbox.enabled = YES;
  } else {
    const bool values = self.valuesCheckbox.state == NSControlStateValueOn;
    const bool reports = self.reportsCheckbox.state == NSControlStateValueOn;
    if (!values && !reports) {
      self.statusLabel.stringValue = @"Select input values or input reports.";
      return;
    }
    try {
      session_ = std::make_unique<hid_monitor_example::monitoring_session>(
          pqrs::dispatcher::extra::get_shared_dispatcher(),
          log_,
          values,
          reports);
      self.startButton.title = @"Stop";
      self.statusLabel.stringValue = @"Monitoring — see device status in the log";
      self.valuesCheckbox.enabled = NO;
      self.reportsCheckbox.enabled = NO;
    } catch (const std::exception& error) {
      self.statusLabel.stringValue = @"Unable to start monitoring. See the log.";
      log_->append(error.what());
    }
  }
  [self refreshLog];
}

- (void)requestAccess:(id)sender {
  (void)sender;
  (void)IOHIDRequestAccess(kIOHIDRequestTypeListenEvent);
  [self refreshPermission];
}

- (void)openPrivacySettings:(id)sender {
  (void)sender;
  [NSWorkspace.sharedWorkspace openURL:[NSURL URLWithString:@"x-apple.systempreferences:com.apple.preference.security?Privacy_ListenEvent"]];
}

- (void)clearLog:(id)sender {
  (void)sender;
  (void)log_->drain();
  self.logView.string = @"";
}

- (void)refreshPermission {
  const auto permission = IOHIDCheckAccess(kIOHIDRequestTypeListenEvent);
  NSString* access;
  switch (permission) {
    case kIOHIDAccessTypeGranted:
      access = @"granted";
      break;
    case kIOHIDAccessTypeDenied:
      access = @"denied";
      break;
    default:
      access = @"not determined";
      break;
  }
  const BOOL granted = permission == kIOHIDAccessTypeGranted;
  self.permissionLabel.stringValue = granted
                                         ? @"Input Monitoring: granted"
                                         : [NSString stringWithFormat:@"Input Monitoring: %@. Enable HIDDeviceEventsMonitorExample in Privacy & Security to start monitoring.", access];
  [self applyPermissionGranted:granted];
}

- (void)applyPermissionGranted:(BOOL)granted {
  if (permissionStateKnown_ && permissionGranted_ == granted) {
    return;
  }
  // Stop before hiding the controls if permission is revoked during a session.
  if (!granted && session_) {
    [self toggleMonitoring:nil];
  }
  permissionStateKnown_ = YES;
  permissionGranted_ = granted;
  self.startButton.enabled = granted;
  self.monitoringView.hidden = !granted;
  self.requestAccessButton.hidden = granted;
  self.privacySettingsButton.hidden = granted;

  const NSPoint topLeft = NSMakePoint(NSMinX(self.window.frame),
                                      NSMaxY(self.window.frame));
  if (!granted) {
    expandedWindowFrame_ = self.window.frame;
    // Keep hidden content at its full size so autoresizing cannot collapse
    // its children while the permission-only window is compact.
    self.monitoringView.autoresizingMask = NSViewNotSizable;
    self.window.minSize = NSMakeSize(1,
                                     1);
    self.window.styleMask &= ~NSWindowStyleMaskResizable;
    [self.window setContentSize:NSMakeSize(660,
                                           110)];
  } else {
    self.window.styleMask |= NSWindowStyleMaskResizable;
    self.window.minSize = NSMakeSize(860,
                                     400);
    [self.window setFrame:NSMakeRect(NSMinX(self.window.frame),
                                     NSMinY(self.window.frame),
                                     NSWidth(expandedWindowFrame_),
                                     NSHeight(expandedWindowFrame_))
                  display:YES];
  }
  [self.window setFrameTopLeftPoint:topLeft];
  [self.window setFrame:[self.window constrainFrameRect:self.window.frame toScreen:self.window.screen] display:YES];

  const NSRect bounds = self.window.contentView.bounds;
  const CGFloat permissionHeight = granted ? 44 : NSHeight(bounds);
  self.permissionView.frame = NSMakeRect(0,
                                         NSHeight(bounds) - permissionHeight,
                                         NSWidth(bounds),
                                         permissionHeight);
  self.permissionLabel.frame = NSMakeRect(20,
                                          permissionHeight - (granted ? 32 : 54),
                                          NSWidth(bounds) - 40,
                                          granted ? 20 : 38);
  self.requestAccessButton.frame = NSMakeRect(16,
                                              10,
                                              220,
                                              28);
  self.privacySettingsButton.frame = NSMakeRect(240,
                                                10,
                                                190,
                                                28);
  if (granted) {
    self.monitoringView.frame = NSMakeRect(0,
                                           0,
                                           NSWidth(bounds),
                                           NSHeight(bounds) - permissionHeight);
    self.monitoringView.autoresizingMask = NSViewWidthSizable | NSViewHeightSizable;
  }
}

- (void)refreshLog {
  NSMutableString* text = [NSMutableString string];
  for (const auto& line : log_->drain()) {
    NSString* message = [[NSString alloc] initWithBytes:line.data() length:line.size() encoding:NSUTF8StringEncoding];
    [text appendFormat:@"%@\n", message ?: @"(invalid UTF-8 log entry)"];
  }
  if (text.length) {
    const BOOL atBottom = NSMaxY(self.logView.visibleRect) >= NSMaxY(self.logView.bounds) - 4;
    [self.logView.textStorage appendAttributedString:[[NSAttributedString alloc] initWithString:text
                                                                                     attributes:@{NSFontAttributeName : [NSFont monospacedSystemFontOfSize:11 weight:NSFontWeightRegular]}]];
    // Keep the on-screen history bounded as well as the cross-thread buffer.
    if (self.logView.string.length > 120000) {
      NSUInteger cutoff = self.logView.string.length - 100000;
      NSRange newline = [self.logView.string rangeOfString:@"\n"
                                                   options:0
                                                     range:NSMakeRange(cutoff,
                                                                       self.logView.string.length - cutoff)];
      NSUInteger length = newline.location == NSNotFound ? cutoff : NSMaxRange(newline);
      [self.logView.textStorage deleteCharactersInRange:NSMakeRange(0,
                                                                    length)];
    }
    if (atBottom) { [self.logView scrollRangeToVisible:NSMakeRange(self.logView.string.length,
                                                                   0)]; }
  }
}

- (void)applicationWillTerminate:(NSNotification*)notification {
  (void)notification;
  [self.logRefreshTimer invalidate];
  self.logRefreshTimer = nil;
  [self.permissionRefreshTimer invalidate];
  self.permissionRefreshTimer = nil;
  // No callback synchronously uses the main queue. Session destruction waits
  // for discovery and native device cleanup before either run loop is stopped.
  session_.reset();
  pqrs::osx::iokit_hid_device_events_monitor::terminate_shared_run_loop_thread();
  pqrs::osx::iokit_service_monitor::terminate_shared_run_loop_thread();
  pqrs::dispatcher::extra::terminate_shared_dispatcher();
  log_.reset();
  if ([NSProcessInfo.processInfo.arguments containsObject:@"--smoke-test"]) {
    NSLog(@"HID monitor example smoke check completed");
  }
}

- (BOOL)applicationShouldTerminateAfterLastWindowClosed:(NSApplication*)sender {
  (void)sender;
  return YES;
}

- (void)buildWindow {
  self.window = [[NSWindow alloc] initWithContentRect:NSMakeRect(0,
                                                                 0,
                                                                 960,
                                                                 600)
                                            styleMask:NSWindowStyleMaskTitled | NSWindowStyleMaskClosable | NSWindowStyleMaskMiniaturizable | NSWindowStyleMaskResizable
                                              backing:NSBackingStoreBuffered
                                                defer:NO];
  self.window.title = @"HID Device Events Monitor Example";
  self.window.minSize = NSMakeSize(860,
                                   400);
  [self.window center];
  NSView* content = self.window.contentView;
  expandedWindowFrame_ = self.window.frame;
  self.permissionView = [[NSView alloc] initWithFrame:NSMakeRect(0,
                                                                 514,
                                                                 960,
                                                                 86)];
  self.permissionView.autoresizingMask = NSViewWidthSizable | NSViewMinYMargin;
  [content addSubview:self.permissionView];
  self.monitoringView = [[NSView alloc] initWithFrame:NSMakeRect(0,
                                                                 0,
                                                                 960,
                                                                 514)];
  self.monitoringView.autoresizingMask = NSViewWidthSizable | NSViewHeightSizable;
  [content addSubview:self.monitoringView];

  self.permissionLabel = [NSTextField labelWithString:@""];
  self.permissionLabel.frame = NSMakeRect(20,
                                          48,
                                          920,
                                          20);
  self.permissionLabel.usesSingleLineMode = NO;
  self.permissionLabel.lineBreakMode = NSLineBreakByWordWrapping;
  self.permissionLabel.autoresizingMask = NSViewWidthSizable | NSViewMinYMargin;
  [self.permissionView addSubview:self.permissionLabel];

  self.requestAccessButton = [NSButton buttonWithTitle:@"Request Input Monitoring" target:self action:@selector(requestAccess:)];
  self.requestAccessButton.frame = NSMakeRect(16,
                                              10,
                                              220,
                                              28);
  [self.permissionView addSubview:self.requestAccessButton];
  self.privacySettingsButton = [NSButton buttonWithTitle:@"Open Privacy Settings" target:self action:@selector(openPrivacySettings:)];
  self.privacySettingsButton.frame = NSMakeRect(240,
                                                10,
                                                190,
                                                28);
  [self.permissionView addSubview:self.privacySettingsButton];

  self.valuesCheckbox = [NSButton checkboxWithTitle:@"Input values" target:nil action:nil];
  self.valuesCheckbox.frame = NSMakeRect(20,
                                         486,
                                         140,
                                         24);
  self.valuesCheckbox.state = NSControlStateValueOn;
  self.valuesCheckbox.autoresizingMask = NSViewMinYMargin;
  [self.monitoringView addSubview:self.valuesCheckbox];
  self.reportsCheckbox = [NSButton checkboxWithTitle:@"Input reports (all report IDs)" target:nil action:nil];
  self.reportsCheckbox.frame = NSMakeRect(170,
                                          486,
                                          240,
                                          24);
  self.reportsCheckbox.autoresizingMask = NSViewMinYMargin;
  [self.monitoringView addSubview:self.reportsCheckbox];

  self.startButton = [NSButton buttonWithTitle:@"Start" target:self action:@selector(toggleMonitoring:)];
  self.startButton.frame = NSMakeRect(20,
                                      446,
                                      90,
                                      28);
  self.startButton.autoresizingMask = NSViewMinYMargin;
  [self.monitoringView addSubview:self.startButton];
  NSButton* clear = [NSButton buttonWithTitle:@"Clear Log" target:self action:@selector(clearLog:)];
  clear.frame = NSMakeRect(116,
                           446,
                           100,
                           28);
  clear.autoresizingMask = NSViewMinYMargin;
  [self.monitoringView addSubview:clear];
  self.statusLabel = [NSTextField labelWithString:@"Stopped — Start to observe keyboards, mice and pointers."];
  self.statusLabel.frame = NSMakeRect(230,
                                      450,
                                      710,
                                      20);
  self.statusLabel.autoresizingMask = NSViewWidthSizable | NSViewMinYMargin;
  [self.monitoringView addSubview:self.statusLabel];

  NSScrollView* scroll = [[NSScrollView alloc] initWithFrame:NSMakeRect(20,
                                                                        20,
                                                                        920,
                                                                        414)];
  scroll.autoresizingMask = NSViewWidthSizable | NSViewHeightSizable;
  scroll.hasVerticalScroller = YES;
  scroll.hasHorizontalScroller = YES;
  self.logView = [[NSTextView alloc] initWithFrame:scroll.bounds];
  self.logView.editable = NO;
  self.logView.font = [NSFont monospacedSystemFontOfSize:11 weight:NSFontWeightRegular];
  self.logView.verticallyResizable = YES;
  self.logView.horizontallyResizable = YES;
  self.logView.textContainer.widthTracksTextView = NO;
  self.logView.textContainer.containerSize = NSMakeSize(CGFLOAT_MAX,
                                                        CGFLOAT_MAX);
  scroll.documentView = self.logView;
  [self.monitoringView addSubview:scroll];
  [self.window makeKeyAndOrderFront:nil];
  [NSApp activateIgnoringOtherApps:YES];
}
@end
