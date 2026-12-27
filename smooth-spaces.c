// smooth-spaces — デスクトップの切り替えを、どの fps でも 60Hz のときと同じ動きにする。
//
//   smooth-spaces [速さ]      1 = 60Hz のときの本来の速さ（既定）
//   smooth-spaces --log [速さ] スワイプの数値を標準エラーに出す（ふだんは何も残さない）
//   smooth-spaces --test      Dock の式と突き合わせる
//
// Dock は指を離したあと、1コマごとに次の計算をする（macOS 27.0 の Dock から読んだ）。
//     v = v * 0.695 + 2 * (目標 - x)
//     x = x + v * 1コマの秒数
// ばねと減衰はコマ数で進み、移動だけが秒数で進むので、120Hz では遅く、別の動きになる。
// ここでは指の動きはそのまま Dock に渡し、離したあとを 60Hz の計算で先に求めて、
// 実時間で読み出しながら渡す。端での跳ね返りも Dock と同じ式で行う。
// イベントの組み立ては joshuarli/iss（LICENSE）から。
#include <ApplicationServices/ApplicationServices.h>
#include <CoreFoundation/CoreFoundation.h>
#include <dispatch/dispatch.h>
#include <math.h>
#include <limits.h>
#include <mach-o/dyld.h>
#include <mach/mach_time.h>
#include <signal.h>
#include <string.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <sys/sysctl.h>
#include <fcntl.h>
#include <sys/file.h>
#include <unistd.h>

// These are private CGEvent fields used by the WindowServer and Dock for
// trackpad gesture routing. They were discovered via reverse engineering.
static const CGEventField kCGSEventTypeField            = 55;  // real event type
static const CGEventField kCGEventGestureHIDType        = 110; // IOHIDEventType
static const CGEventField kCGEventGestureSwipeMotion    = 123; // horiz vs vert
static const CGEventField kCGEventGestureSwipeProgress  = 124; // cumulative distance
static const CGEventField kCGEventGestureSwipeVelocityX = 129;
static const CGEventField kCGEventGestureSwipeVelocityY = 130;
static const CGEventField kCGEventGesturePhase          = 132; // began/changed/ended
static const CGEventField kCGEventGestureSwipeMask      = 115;
static const CGEventField kCGEventGestureSwipePositionX = 125;
static const CGEventField kCGEventGestureSwipePositionY = 126;
static const CGEventField kCGEventGesturePhaseAlias     = 134;
static const CGEventField kCGEventGestureInverted       = 136;
static const CGEventField kCGEventGestureZoomDeltaY     = 138;
static const CGEventField kCGEventSourceProcessAlias    = 169;
static const CGEventField kCGEventRawIOHIDPayload       = 4205;

enum { kCGSEventGesture = 29, kCGSEventDockControl = 30 };
enum { kIOHIDEventTypeDockSwipe = 23 };
enum { kCGGestureMotionHorizontal = 1 };
enum { kGestureBegan = 1, kGestureChanged = 2, kGestureEnded = 4, kGestureCancelled = 8 };

extern int CGSMainConnectionID(void);
extern CFArrayRef CGSCopyManagedDisplaySpaces(int cid);

// macOS 27 validates synthetic dock swipes against this serialized IOHID
// queue payload, which is attached to CGEvent field 4205.
#pragma pack(push, 1)

typedef struct {
    uint32_t size;
    uint32_t type;
    uint32_t options;
    uint8_t depth;
    uint8_t reserved[3];
} IOHIDEventBase;

typedef struct {
    IOHIDEventBase base;
    int32_t position_x;
    int32_t position_y;
    int32_t position_z;
    uint32_t swipe_mask;
    uint16_t gesture_motion;
    uint16_t gesture_flavor;
    int32_t swipe_progress;
} IOHIDFluidTouchGestureData;

typedef struct {
    IOHIDEventBase base;
    int32_t velocity_x;
    int32_t velocity_y;
    int32_t velocity_z;
} IOHIDVelocityEventData;

typedef struct {
    uint64_t timestamp;
    uint64_t sender_id;
    uint32_t options;
    uint32_t attribute_length;
    uint32_t event_count;
} IOHIDSystemQueueElementHeader;

#pragma pack(pop)

_Static_assert(sizeof(IOHIDEventBase) == 16, "unexpected IOHID event base layout");
_Static_assert(sizeof(IOHIDFluidTouchGestureData) == 40,
               "unexpected IOHID fluid gesture layout");
_Static_assert(sizeof(IOHIDVelocityEventData) == 28,
               "unexpected IOHID velocity layout");
_Static_assert(sizeof(IOHIDSystemQueueElementHeader) == 28,
               "unexpected IOHID queue header layout");

static const uint32_t kIOHIDEventTypeVelocity = 9;
static const uint32_t kIOHIDEventTypeFluidTouchGesture = 23;
static const uint16_t kIOHIDGestureFlavorDockPrimary = 3;

static int32_t double_to_fixed1616(double value) {
    int32_t fixed = (int32_t)(value * 65536.0);
    if (fixed == 0 && value != 0.0) return value > 0.0 ? 1 : -1;
    return fixed;
}

static uint8_t *generate_iohid_payload(CGEventRef event, size_t *out_length) {
    int64_t phase = CGEventGetIntegerValueField(event, (CGEventField)132);
    int64_t motion = CGEventGetIntegerValueField(event, (CGEventField)123);
    double progress = CGEventGetDoubleValueField(event, (CGEventField)124);
    double pos_x = CGEventGetDoubleValueField(event, kCGEventGestureSwipePositionX);
    double pos_y = CGEventGetDoubleValueField(event, kCGEventGestureSwipePositionY);
    double vel_x = CGEventGetDoubleValueField(event, (CGEventField)129);
    double vel_y = CGEventGetDoubleValueField(event, (CGEventField)130);
    int64_t swipe_mask = CGEventGetIntegerValueField(event, kCGEventGestureSwipeMask);

    bool include_velocity = (vel_x != 0.0 || vel_y != 0.0 || phase == 4);
    uint32_t event_count = include_velocity ? 2 : 1;
    size_t payload_length = sizeof(IOHIDSystemQueueElementHeader)
                          + sizeof(IOHIDFluidTouchGestureData);
    if (include_velocity) payload_length += sizeof(IOHIDVelocityEventData);

    uint8_t *payload = malloc(payload_length);
    if (!payload) return NULL;
    memset(payload, 0, payload_length);

    IOHIDSystemQueueElementHeader *header = (IOHIDSystemQueueElementHeader *)payload;
    uint64_t timestamp = CGEventGetTimestamp(event);
    header->timestamp = timestamp ? timestamp : mach_absolute_time();
    header->event_count = event_count;

    IOHIDFluidTouchGestureData *fluid =
        (IOHIDFluidTouchGestureData *)(payload + sizeof(IOHIDSystemQueueElementHeader));
    fluid->base.size = sizeof(IOHIDFluidTouchGestureData);
    fluid->base.type = kIOHIDEventTypeFluidTouchGesture;
    fluid->base.options = (uint32_t)((phase & 0xFF) << 24);
    fluid->position_x = double_to_fixed1616(pos_x);
    fluid->position_y = double_to_fixed1616(pos_y);
    fluid->swipe_mask = (uint32_t)swipe_mask;
    fluid->gesture_motion = (uint16_t)motion;
    fluid->gesture_flavor = kIOHIDGestureFlavorDockPrimary;
    fluid->swipe_progress = double_to_fixed1616(progress);

    if (include_velocity) {
        IOHIDVelocityEventData *velocity = (IOHIDVelocityEventData *)
            (payload + sizeof(IOHIDSystemQueueElementHeader)
             + sizeof(IOHIDFluidTouchGestureData));
        velocity->base.size = sizeof(IOHIDVelocityEventData);
        velocity->base.type = kIOHIDEventTypeVelocity;
        velocity->base.depth = 1;
        velocity->velocity_x = double_to_fixed1616(vel_x);
        velocity->velocity_y = double_to_fixed1616(vel_y);
    }

    *out_length = payload_length;
    return payload;
}

// Adds the raw IOHID payload needed for synthetic dock swipes on macOS 27.
static CGEventRef augment_dock_swipe_event(CGEventRef event) {
    if (!event) return NULL;

    CFDataRef data = CGEventCreateData(kCFAllocatorDefault, event);
    if (!data) return NULL;

    const uint8_t *bytes = CFDataGetBytePtr(data);
    CFIndex length = CFDataGetLength(data);
    if (length < 4 || bytes[0] != 0 || bytes[1] != 0
        || bytes[2] != 0 || bytes[3] != 2) {
        CFRelease(data);
        return NULL;
    }

    size_t payload_length = 0;
    uint8_t *payload = generate_iohid_payload(event, &payload_length);
    if (!payload) {
        CFRelease(data);
        return NULL;
    }

    size_t new_length = (size_t)length + 4 + payload_length;
    uint8_t *new_bytes = malloc(new_length);
    if (!new_bytes) {
        free(payload);
        CFRelease(data);
        return NULL;
    }

    memcpy(new_bytes, bytes, length);
    new_bytes[length] = (uint8_t)(payload_length >> 8);
    new_bytes[length + 1] = (uint8_t)payload_length;
    new_bytes[length + 2] = (uint8_t)(kCGEventRawIOHIDPayload >> 8);
    new_bytes[length + 3] = (uint8_t)kCGEventRawIOHIDPayload;
    memcpy(new_bytes + length + 4, payload, payload_length);

    free(payload);
    CFRelease(data);

    CFDataRef new_data = CFDataCreate(kCFAllocatorDefault, new_bytes, (CFIndex)new_length);
    free(new_bytes);
    if (!new_data) return NULL;

    CGEventRef result = CGEventCreateFromData(kCFAllocatorDefault, new_data);
    CFRelease(new_data);
    return result;
}

// ---- Dock の動き ----
// x は、左端のデスクトップを 0、右端を 1 とした位置。

static const double kFrame = 1.0 / 60.0;
static const double kFriction = 0.695, kPull = 2.0;
static const double kEdgeFriction = 0.85, kEdgePull = 0.8;
static const double kStill = 0.01;

enum { kMaxFrames = 600 };

typedef struct { double x[kMaxFrames + 1]; int last; } Path;

// Dock の1コマ。止まったら true。
static bool dock_step(double *x, double *v, double start, double target,
                      bool bounce, double near, double frame) {
    *v = *v * kFriction + kPull * (target - *x);
    *x += *v * frame;
    if (!bounce && ((start < target && target < *x) || (target < start && *x < target))) {
        *x = target;                            // 着いた
        return true;
    }
    if (*x < 0.0) *v = *v * kEdgeFriction - *x * kEdgePull;
    else if (*x > 1.0) *v = *v * kEdgeFriction - (*x - 1.0) * kEdgePull;
    return fabs(*v) < kStill && fabs(*x - target) < near;
}

static void make_path(Path *path, double x, double v, double target, bool bounce, double near) {
    double start = x;
    path->x[0] = x;
    path->last = 0;
    while (path->last < kMaxFrames) {
        bool done = dock_step(&x, &v, start, target, bounce, near, kFrame);
        path->x[++path->last] = done ? target : x;
        if (done) break;
    }
    path->x[path->last] = target;
}

// コマの間は、前後のコマを通るなめらかな曲線で埋める。コマの上では Dock の値と一致する。
static double path_at(const Path *path, double seconds) {
    double f = seconds / kFrame;
    if (f <= 0.0) return path->x[0];
    if (f >= path->last) return path->x[path->last];
    int i = (int)f;
    double t = f - i, b = path->x[i], c = path->x[i + 1];
    double a = i > 0 ? path->x[i - 1] : 2.0 * b - c;
    double d = i + 2 <= path->last ? path->x[i + 2] : c;
    double m = (c - a) / 2.0, n = (d - b) / 2.0;
    return b + t * (m + t * (3.0 * (c - b) - 2.0 * m - n + t * (2.0 * (b - c) + m + n)));
}

// 端からはみ出した指の動きを、Dock が縮める式と、その逆。
static double soften(double x, int count) {
    double over = x < 0.0 ? -x : (x > 1.0 ? x - 1.0 : 0.0);
    if (over == 0.0) return x;
    double y = 0.25 * over / (1.0 + over * count / 0.75);
    return x < 0.0 ? -y : 1.0 + y;
}
static double unsoften(double x, int count) {
    double over = x < 0.0 ? -x : (x > 1.0 ? x - 1.0 : 0.0);
    if (over == 0.0) return x;
    double room = fmax(0.25 - over * count / 0.75, 0.002);
    double y = over / room;
    return x < 0.0 ? -y : 1.0 + y;
}

// ---- 状態 ----

static double speed = 1.0;
static bool logging;
static CFMachPortRef tap;
static bool tap_enabled;
static bool tracking;            // 指が触れている
static int count = 1, space;     // デスクトップの数と、Dock が今いると思っている番号
static double base;              // 触れたときの位置
static double finger;            // 指の進み具合。右のデスクトップへ向かうのが正

static bool animating, cancelled;
static double sign, started, ended;
static int posted;
static Path path;
static CFRunLoopTimerRef timer;
static CGEventRef real_end;      // 動きが終わってから Dock に渡す、本物の終わり

static int pending_dock, pending_companion; // 自分が送って、まだ戻ってきていない数
static int pending_end;          // 渡し直した本物の終わりの数
static bool marks_seen;          // 送った印が戻ってくると確かめられた

// テストでは、送ったものを溜めて、時計も手で進める。
static bool testing;
static double test_time;
static CFMutableArrayRef test_queue;

static double now(void) { return testing ? test_time : CFAbsoluteTimeGetCurrent(); }

static void send(CGEventRef ev, bool own) {
    if (!testing) { CGEventPost(kCGSessionEventTap, ev); return; }
    if (own) CGEventSetIntegerValueField(ev, kCGEventSourceUnixProcessID, getpid());
    CFArrayAppendValue(test_queue, ev);
}

static void wake_timer(double when) {
    if (timer) CFRunLoopTimerSetNextFireDate(timer, when);
}

static bool is_dock_swipe(CGEventRef ev) {
    return CGEventGetIntegerValueField(ev, kCGEventGestureHIDType) == kIOHIDEventTypeDockSwipe
        && CGEventGetIntegerValueField(ev, kCGEventGestureSwipeMotion) == kCGGestureMotionHorizontal;
}

static void post_companion(void) {
    CGEventRef ev = CGEventCreate(NULL);
    if (!ev) return;
    CGEventSetIntegerValueField(ev, kCGSEventTypeField, kCGSEventGesture);
    pending_companion++;
    send(ev, true);
    CFRelease(ev);
}

// value は右向きが正。Dock は、向きの印がない出来事を逆向きに読む。
static void post_phase(int phase, double value) {
    CGEventRef ev = CGEventCreate(NULL);
    if (!ev) return;
    CGEventSetIntegerValueField(ev, kCGSEventTypeField, kCGSEventDockControl);
    CGEventSetIntegerValueField(ev, kCGEventGestureHIDType, kIOHIDEventTypeDockSwipe);
    CGEventSetIntegerValueField(ev, kCGEventGesturePhase, phase);
    CGEventSetIntegerValueField(ev, kCGEventGesturePhaseAlias, phase);
    CGEventSetIntegerValueField(ev, kCGEventGestureSwipeMotion, kCGGestureMotionHorizontal);
    CGEventSetDoubleValueField(ev, kCGEventGestureSwipeProgress, -value);
    CGEventSetDoubleValueField(ev, kCGEventGestureZoomDeltaY, 3.0);
    CGEventSetDoubleValueField(ev, kCGEventSourceProcessAlias, (double)mach_absolute_time());
    CGEventSetDoubleValueField(ev, kCGEventGestureSwipePositionX, 0.1);
    CGEventRef full = augment_dock_swipe_event(ev);
    CFRelease(ev);
    if (!full) return;
    pending_dock++;
    send(full, true);
    CFRelease(full);
    post_companion();
}

// 自分が送ったイベントか。本物と入り混じるので、数ではなく印で見分ける。
static bool is_own_dock_event(CGEventRef ev) {
    // 渡し直した本物の終わりには自分の印が付かない。中身を 0 にしてあるので、それで見分ける。
    // 次のスワイプの途中に戻ってくることがあり、取り違えると左へ戻してしまう。
    if (pending_end > 0
        && CGEventGetIntegerValueField(ev, kCGEventGesturePhase) & (kGestureEnded | kGestureCancelled)
        && CGEventGetDoubleValueField(ev, kCGEventGestureSwipeProgress) == 0.0
        && CGEventGetDoubleValueField(ev, kCGEventGestureSwipeVelocityX) == 0.0
        && CGEventGetIntegerValueField(ev, kCGEventSourceUnixProcessID) != getpid()) {
        pending_end--;
        return true;
    }
    bool marked = CGEventGetIntegerValueField(ev, kCGEventSourceUnixProcessID) == getpid();
    if (marked) marks_seen = true;
    if (!marked && (marks_seen || pending_dock == 0)) return false;
    if (pending_dock > 0) pending_dock--;
    return true;
}

// 指のある画面の、デスクトップの数と今の番号を読む。
static void read_spaces(CGPoint point) {
    if (testing) return;
    CFArrayRef displays = CGSCopyManagedDisplaySpaces(CGSMainConnectionID());
    if (!displays) return;
    CFStringRef wanted = NULL;
    CGDirectDisplayID display;
    uint32_t found = 0;
    if (CGGetDisplaysWithPoint(point, 1, &display, &found) == kCGErrorSuccess && found) {
        CFUUIDRef uuid = CGDisplayCreateUUIDFromDisplayID(display);
        if (uuid) { wanted = CFUUIDCreateString(NULL, uuid); CFRelease(uuid); }
    }
    CFDictionaryRef chosen = NULL;
    for (CFIndex i = 0; i < CFArrayGetCount(displays); i++) {
        CFDictionaryRef d = CFArrayGetValueAtIndex(displays, i);
        CFStringRef name = CFDictionaryGetValue(d, CFSTR("Display Identifier"));
        if (!chosen || (name && wanted && CFEqual(name, wanted))) chosen = d;
    }
    if (chosen) {
        CFArrayRef spaces = CFDictionaryGetValue(chosen, CFSTR("Spaces"));
        CFDictionaryRef current = CFDictionaryGetValue(chosen, CFSTR("Current Space"));
        CFNumberRef active = current ? CFDictionaryGetValue(current, CFSTR("ManagedSpaceID")) : NULL;
        CFIndex n = spaces ? CFArrayGetCount(spaces) : 0;
        count = n > 0 ? (int)n : 1;
        for (CFIndex i = 0; active && i < n; i++) {
            CFNumberRef id = CFDictionaryGetValue(CFArrayGetValueAtIndex(spaces, i), CFSTR("ManagedSpaceID"));
            if (id && CFEqual(id, active)) space = (int)i;
        }
    }
    if (wanted) CFRelease(wanted);
    CFRelease(displays);
}

static double place(int index) { return count > 1 ? (double)index / (count - 1) : 0.0; }

static double current_x(void) {
    return animating ? path_at(&path, (now() - started) * speed)
                     : soften(base + finger / count, count);
}

static void post_x(double x) {
    post_phase(kGestureChanged, (unsoften(x, count) - base) * count);
}

// 動きを終える。行き先は向きだけで決まるので、Dock も同じデスクトップに着く。
static void finish(void) {
    if (!animating) return;
    animating = false;
    ended = now();
    wake_timer(now() + 1e9);
    post_phase(cancelled ? kGestureCancelled : kGestureEnded, sign);
    if (real_end) {
        pending_end++;
        send(real_end, false);
        CFRelease(real_end);
        real_end = NULL;
    }
    if (logging) fprintf(stderr, "space %d/%d  %.0f ms  %d steps\n",
            space + 1, count, (ended - started) * 1000.0, posted);
}

static void tick(CFRunLoopTimerRef t, void *info) {
    (void)t; (void)info;
    if (!animating) return;
    double seconds = (now() - started) * speed;
    post_x(path_at(&path, seconds));
    posted++;
    if (seconds >= path.last * kFrame) finish();
}

// 指を離した。velocity は右向きが正。
static void release(double value, double velocity, bool cancel) {
    double x = soften(base + finger / count, count);
    double v = velocity / count;
    if (x < 0.0 || x > 1.0) v *= 0.25;
    int next = cancel ? space : space + (value > 0.0 ? 1 : -1);
    bool bounce = next < 0 || next >= count;
    if (!bounce) space = next;
    sign = value > 0.0 ? 1.0 : -1.0;
    cancelled = cancel;
    make_path(&path, x, v, place(space), bounce, 0.0005 / count);
    started = now(); posted = 0; animating = true;
    wake_timer(started);
}

static void begin(CGPoint point) {
    if (animating) {
        base = current_x();            // 動いている途中でつかんだ。そこから続ける
        finish();
    } else {
        if (now() - ended > 1.0) read_spaces(point);
        base = place(space);
    }
    finger = 0.0;
    post_phase(kGestureBegan, 0.0);
}

static void reset(void) {
    if (animating) finish();
    if (tracking) post_phase(kGestureCancelled, 0.0);
    tracking = false;
    ended = 0.0;
    pending_dock = pending_companion = pending_end = 0;
}

static CGEventRef on_event(CGEventTapProxy proxy, CGEventType type, CGEventRef ev, void *ctx) {
    (void)proxy; (void)ctx;
    if (type == kCGEventTapDisabledByUserInput || type == kCGEventTapDisabledByTimeout) {
        reset();
        tap_enabled = AXIsProcessTrusted();
        CGEventTapEnable(tap, tap_enabled);
        return ev;
    }

    int kind = (int)CGEventGetIntegerValueField(ev, kCGSEventTypeField);
    if (kind == kCGSEventGesture) {
        if (pending_companion > 0) { pending_companion--; return ev; }
        return tracking ? NULL : ev;
    }
    if (kind != kCGSEventDockControl || !is_dock_swipe(ev) || is_own_dock_event(ev)) return ev;

    int phase = (int)CGEventGetIntegerValueField(ev, kCGEventGesturePhase);
    double way = CGEventGetIntegerValueField(ev, kCGEventGestureInverted) & 1 ? 1.0 : -1.0;
    double value = way * CGEventGetDoubleValueField(ev, kCGEventGestureSwipeProgress);
    double velocity = way * CGEventGetDoubleValueField(ev, kCGEventGestureSwipeVelocityX);

    if (phase == kGestureBegan) {
        begin(CGEventGetLocation(ev));
        tracking = true;
    } else if (!tracking) {
        return ev;
    } else if (phase == kGestureEnded || phase == kGestureCancelled) {
        tracking = false;
        if (logging) fprintf(stderr, "release way %.0f  p %.3f (last %.3f)  v %.3f  phase %d\n",
                way, value, finger, velocity, phase);
        CGEventSetDoubleValueField(ev, kCGEventGestureSwipeVelocityX, 0);
        CGEventSetDoubleValueField(ev, kCGEventGestureSwipeVelocityY, 0);
        CGEventSetDoubleValueField(ev, kCGEventGestureSwipeProgress, 0);
        real_end = CGEventCreateCopy(ev);
        double moved = value != 0.0 ? value : finger;
        release(moved, velocity, phase == kGestureCancelled || moved == 0.0);
    } else {
        finger = value;
        post_phase(kGestureChanged, finger);
    }
    return NULL;
}

// 確認用: SIGUSR1 で右、SIGUSR2 で左に切り替える。
static void demo(double way) {
    if (tracking || !tap_enabled) return;
    CGEventRef ev = CGEventCreate(NULL);
    CGPoint point = CGEventGetLocation(ev);
    CFRelease(ev);
    begin(point);
    release(way, 0.0, false);
}

static void on_signal(int number, dispatch_block_t block) {
    signal(number, SIG_IGN);
    dispatch_source_t source = dispatch_source_create(
        DISPATCH_SOURCE_TYPE_SIGNAL, (uintptr_t)number, 0, dispatch_get_main_queue());
    dispatch_source_set_event_handler(source, block);
    dispatch_resume(source);
}

// 本物のスワイプの代わり。送ったものは、次の本物のあとに戻ってくる。
static void test_event(int phase, double value, double velocity) {
    CGEventRef ev = CGEventCreate(NULL);
    CGEventSetIntegerValueField(ev, kCGSEventTypeField, kCGSEventDockControl);
    CGEventSetIntegerValueField(ev, kCGEventGestureHIDType, kIOHIDEventTypeDockSwipe);
    CGEventSetIntegerValueField(ev, kCGEventGestureSwipeMotion, kCGGestureMotionHorizontal);
    CGEventSetIntegerValueField(ev, kCGEventGesturePhase, phase);
    CGEventSetIntegerValueField(ev, kCGEventGestureInverted, 1);
    CGEventSetIntegerValueField(ev, kCGEventSourceUnixProcessID, 0);
    CGEventSetDoubleValueField(ev, kCGEventGestureSwipeProgress, value);
    CGEventSetDoubleValueField(ev, kCGEventGestureSwipeVelocityX, velocity);
    on_event(NULL, kCGSEventDockControl, ev, NULL);
    CFRelease(ev);
    while (CFArrayGetCount(test_queue) > 0) {
        CGEventRef back = (CGEventRef)CFRetain(CFArrayGetValueAtIndex(test_queue, 0));
        CFArrayRemoveValueAtIndex(test_queue, 0);
        on_event(NULL, kCGSEventDockControl, back, NULL);
        CFRelease(back);
    }
}
static void test_wait(double seconds) {
    for (double end = test_time + seconds; test_time < end; test_time += 1.0 / 240) tick(NULL, NULL);
}
static int test_swipes(int from, double way, int times, double gap) {
    count = 7; space = from; ended = test_time;
    for (int i = 0; i < times; i++) {
        test_event(kGestureBegan, 0, 0);
        for (int j = 1; j <= 4; j++) { test_wait(0.008); test_event(kGestureChanged, way * 0.07 * j, 0); }
        test_event(kGestureEnded, way * 0.28, way * 4);
        test_wait(gap);
    }
    test_wait(2.0);
    return space;
}

static int test(void) {
    int bad = 0;
    testing = true;
    test_queue = CFArrayCreateMutable(NULL, 0, &kCFTypeArrayCallBacks);
    freopen("/dev/null", "w", stderr);
    const double gaps[] = {0.02, 0.1, 0.2, 0.35, 0.8};
    for (size_t i = 0; i < 5; i++) {
        int right = test_swipes(0, 1, 5, gaps[i]), left = test_swipes(6, -1, 5, gaps[i]);
        int edge = test_swipes(5, 1, 3, gaps[i]);
        printf("5 swipes, %3.0f ms apart: right 1->%d  left 7->%d  edge 6->%d\n",
               gaps[i] * 1000, right + 1, left + 1, edge + 1);
        if (right != 5 || left != 1 || edge != 6) bad++;
    }
    const double cases[][4] = {   // 出発, 初速, 目標, 跳ね返るか
        {0, 0, 1.0 / 6, 0}, {0.05, 0.4, 1.0 / 6, 0}, {0.5, -1.5, 2.0 / 6, 0},
        {0.1, 0, 0, 0}, {-0.01, -0.1, 0, 1}, {1.01, 0.1, 1, 1},
    };
    for (size_t i = 0; i < sizeof(cases) / sizeof(cases[0]); i++) {
        const double *c = cases[i];
        make_path(&path, c[0], c[1], c[2], c[3] != 0, 0.0005 / 7);
        double x = c[0], v = c[1], worst = 0;
        int n = 0, m = 0;
        for (bool done = false; !done && n < kMaxFrames;) {
            done = dock_step(&x, &v, c[0], c[2], c[3] != 0, 0.0005 / 7, kFrame);
            n++;
            if (!done) worst = fmax(worst, fabs(path_at(&path, n * kFrame) - x));
        }
        x = c[0]; v = c[1];
        for (bool done = false; !done && m < kMaxFrames;) {
            done = dock_step(&x, &v, c[0], c[2], c[3] != 0, 0.0005 / 7, 1.0 / 120.0);
            m++;
        }
        printf("%zu: Dock at 60 Hz %4.0f ms, at 120 Hz %4.0f ms, smooth-spaces %4.0f ms, error %.1e\n",
               i, n * 1000.0 / 60, m * 1000.0 / 120, path.last * 1000.0 / 60, worst);
        if (worst > 1e-9 || path.last != n) bad++;
    }
    for (double x = -0.02; x < 1.02; x += 0.001)
        if (fabs(soften(unsoften(x, 7), 7) - x) > 1e-9) bad++;
    if (bad) printf("%d failed\n", bad);
    else printf("all passed\n");
    return bad != 0;
}

int main(int argc, char **argv) {
    if (argc > 1 && strcmp(argv[1], "--test") == 0) return test();
    for (int i = 1; i < argc; i++) {
        if (strcmp(argv[i], "--log") == 0) logging = true;
        else if (atof(argv[i]) > 0.0) speed = atof(argv[i]);
        else { fprintf(stderr, "usage: smooth-spaces [--log] [speed] | --test\n"); return 0; }
    }

    char version[32] = "";
    size_t size = sizeof(version);
    sysctlbyname("kern.osproductversion", version, &size, NULL, 0);
    // 0 で終わると、launchd は起動し直さない。
    if (atoi(version) < 27) {
        fprintf(stderr, "smooth-spaces needs macOS 27 (this is %s)\n", version);
        return 0;
    }
    if (strcmp(version, "27.0") != 0)
        fprintf(stderr, "smooth-spaces is only tested on macOS 27.0 (this is %s)\n", version);

    // 2つ動くと同じスワイプを取り合うので、1つだけにする。
    char lock[1024];
    snprintf(lock, sizeof(lock), "%s/Library/Caches/smooth-spaces.lock", getenv("HOME"));
    int file = open(lock, O_CREAT | O_RDWR | O_CLOEXEC, 0600);
    if (file >= 0 && flock(file, LOCK_EX | LOCK_NB) != 0) {
        printf("smooth-spaces is already running; there is no need to open it.\n");
        return 0;
    }

    // 許可は起動し直すまで見えないことがあるので、待つ間は自分を起動し直す。
    const void *key = kAXTrustedCheckOptionPrompt;
    const void *yes = getenv("SMOOTH_SPACES_WAITING") ? kCFBooleanFalse : kCFBooleanTrue;
    CFDictionaryRef options = CFDictionaryCreate(NULL, &key, &yes, 1,
        &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);
    bool trusted = AXIsProcessTrustedWithOptions(options);
    CFRelease(options);
    if (!trusted) {
        setenv("SMOOTH_SPACES_WAITING", "1", 1);
        sleep(3);
        char self[PATH_MAX];
        uint32_t length = sizeof(self);
        if (_NSGetExecutablePath(self, &length) == 0) execv(self, argv);
        return 1;
    }

    tap = CGEventTapCreate(kCGSessionEventTap, kCGHeadInsertEventTap, kCGEventTapOptionDefault,
        (1ULL << kCGSEventGesture) | (1ULL << kCGSEventDockControl), on_event, NULL);
    if (!tap) { fprintf(stderr, "could not receive trackpad events\n"); return 1; }
    CFRunLoopSourceRef source = CFMachPortCreateRunLoopSource(NULL, tap, 0);
    CFRunLoopAddSource(CFRunLoopGetMain(), source, kCFRunLoopCommonModes);
    timer = CFRunLoopTimerCreate(NULL, now() + 1e9, 1.0 / 240.0, 0, 0, tick, NULL);
    CFRunLoopAddTimer(CFRunLoopGetMain(), timer, kCFRunLoopCommonModes);
    CGEventTapEnable(tap, true);
    tap_enabled = true;

    on_signal(SIGUSR1, ^{ demo(1.0); });
    on_signal(SIGUSR2, ^{ demo(-1.0); });
    on_signal(SIGTERM, ^{ finish(); exit(0); });

    fprintf(stderr, "ready, speed %.2f\n", speed);
    for (;;) {
        CFRunLoopRunInMode(kCFRunLoopDefaultMode, 30.0, false);
        bool allowed = AXIsProcessTrusted();
        if (allowed != tap_enabled) {
            reset();
            CGEventTapEnable(tap, allowed);
            tap_enabled = allowed;
        }
    }
}
