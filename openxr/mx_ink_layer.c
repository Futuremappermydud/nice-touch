// OpenXR implicit API layer: the Logitech MX Ink stylus's vendor extension,
// XR_LOGITECH_mx_ink_stylus_interaction, on runtimes that don't have it (SteamVR).
//
// nice-touch's SteamVR driver presents the stylus as a Touch controller: tip pressure as the trigger, the middle
// cluster's pressure as the grip, the front and back buttons as A/B, the Meta button as system. Stylus apps
// (Logitech's MX Ink app and others built with Meta's SDK) look for the extension, suggest their stylus actions on
// /interaction_profiles/logitech/mx_ink_stylus_logitech, and treat a hand as a stylus only when
// xrGetCurrentInteractionProfile reports that profile; without the extension they fall back to their Touch bindings.
//
// The layer, between the app (and any loader shims above it) and the runtime:
//  * lists the extension (through its manifest's instance_extensions) and takes it out of xrCreateInstance before the
//    runtime sees it; in an instance that didn't enable it, the layer passes every call straight through;
//  * translates the stylus profile's right-hand bindings to Touch components and merges them with the app's own Touch
//    bindings: the runtime keeps one suggestion per profile, so both go in a single oculus/touch_controller
//    suggestion. The stylus is the right hand, as on Quest: the app's Touch bindings for the right hand are left out
//    (that hand reports the stylus profile, so they don't apply to it) and the left hand keeps them. Apps suggest
//    stylus bindings for both hands; the left-hand ones are ignored, or a left Touch controller would be a stylus too;
//  * reports the stylus profile from xrGetCurrentInteractionProfile for the right hand.
// Not emulated: the buttons' double_tap_logitech and dock_logitech/docked_logitech (their actions stay idle).
//
// Loaded by the Linux OpenXR loader from ~/.local/share/openxr/1/api_layers/implicit.d, and in Lepton's Android
// containers from /vendor/etc/openxr/1/api_layers/implicit.d with the library bind-mounted into each app's lib dir
// (Lepton does this for every .so in /vendor/enabled_vulkan_layers). DISABLE_XR_APILAYER_NICETOUCH_MX_INK=1 turns
// it off.
//
// NICETOUCH_XR_RUNTIME_NAME=<name> (for example in a Steam game's launch options) makes xrGetInstanceProperties report
// that runtime name, in every instance. Some apps only take their Meta code path, the one with stylus support, on
// Meta's runtime ("Oculus"); this lets them try it on SteamVR. Experimental: that path may expect Meta-only features.

#include <math.h>
#include <pthread.h>
#include <stdarg.h>
#include <time.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <openxr/openxr.h>
#include <openxr/openxr_loader_negotiation.h>

#ifdef __ANDROID__
#include <android/log.h>
#endif

#define LAYER_NAME "XR_APILAYER_NICETOUCH_mx_ink"
#define MX_INK_EXTENSION "XR_LOGITECH_mx_ink_stylus_interaction"
#define EXPORT __attribute__((visibility("default")))
#define COUNT(a) (sizeof(a) / sizeof(*(a)))

static const char *const MX_INK_PROFILE = "/interaction_profiles/logitech/mx_ink_stylus_logitech";
static const char *const TOUCH_PROFILE = "/interaction_profiles/oculus/touch_controller";

static void LOG(const char *format, ...) {
    va_list args;
    va_start(args, format);
#ifdef __ANDROID__
    __android_log_vprint(ANDROID_LOG_INFO, "nice-touch-mx-ink", format, args);
#else
    fprintf(stderr, "nice-touch-mx-ink: ");
    vfprintf(stderr, format, args);
    fputc('\n', stderr);
#endif
    va_end(args);
}

// ---------------------------------------------------------------- instance state

static pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER;
static PFN_xrGetInstanceProcAddr next_gipa;
static XrInstance active;  // the instance that enabled the extension (XR_NULL_HANDLE: pass everything through)
static PFN_xrDestroyInstance next_destroy;
static PFN_xrSuggestInteractionProfileBindings next_suggest;
static PFN_xrGetCurrentInteractionProfile next_current;
static PFN_xrPathToString to_string;
static PFN_xrStringToPath to_path;
static const char *runtime_name;  // NICETOUCH_XR_RUNTIME_NAME, or NULL
static PFN_xrGetInstanceProperties next_properties;
static PFN_xrCreateActionSpace next_create_space;
static PFN_xrDestroySpace next_destroy_space;
static PFN_xrLocateSpace next_locate;
static PFN_xrLocateSpaces next_locate_spaces;     // OpenXR 1.1
static PFN_xrLocateSpaces next_locate_spaces_khr;  // XR_KHR_locate_spaces (same signature)

// ---------------------------------------------------------------- stylus pose correction
//
// Apps place their stylus from the grip or aim pose and may expect a different orientation than the one the
// driver gives (along the pen, origin at the tip): Gravity Sketch's stylus showed ~45 degrees pitched forward and a
// little ahead of the real one. Logitech's documentation doesn't define the poses, so the correction is tuned per app:
// a text file "pitch yaw roll x y z" (degrees; metres in the pose's own frame), re-read every 0.5 s:
//   Android: /sdcard/Android/data/<package>/files/nicetouch-mxink-pose.txt
//   Linux:   /tmp/nicetouch-mxink-pose.txt
// No file: the app's built-in default below, if any, else no correction. Applied to the app's right-hand action
// spaces for the stylus grip and aim poses (not the tip pose).

// Built-in corrections, tuned on the Frame (a correction file still overrides them).
static const struct {
    const char *package;
    float pitch, yaw, roll, x, y, z;
} DEFAULT_CORRECTIONS[] = {
    {"com.gravitysketch.gravitysketch", 60, 0, 0, 0, -0.030f, 0.094f},  // Quest build, 2026-12
};

#define MAX_POSE_ACTIONS 16
#define MAX_POSE_SPACES 64
static XrAction pose_actions[MAX_POSE_ACTIONS];
static int pose_action_count;
static XrSpace pose_spaces[MAX_POSE_SPACES];
static int pose_space_count;
static XrPosef correction = {{0, 0, 0, 1}, {0, 0, 0}};
static int has_correction;
static double next_correction_read;
static char correction_path[256];
static char app_package[128];  // Android package name, from /proc/self/cmdline

static double monotonic(void) {
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return t.tv_sec + t.tv_nsec * 1e-9;
}

static XrQuaternionf quat_mul(XrQuaternionf a, XrQuaternionf b) {
    XrQuaternionf r = {a.w * b.x + a.x * b.w + a.y * b.z - a.z * b.y, a.w * b.y - a.x * b.z + a.y * b.w + a.z * b.x,
                       a.w * b.z + a.x * b.y - a.y * b.x + a.z * b.w, a.w * b.w - a.x * b.x - a.y * b.y - a.z * b.z};
    return r;
}

static XrVector3f quat_rotate(XrQuaternionf q, XrVector3f v) {
    XrQuaternionf p = {v.x, v.y, v.z, 0}, c = {-q.x, -q.y, -q.z, q.w};
    XrQuaternionf r = quat_mul(quat_mul(q, p), c);
    XrVector3f out = {r.x, r.y, r.z};
    return out;
}

static XrQuaternionf axis_angle(float x, float y, float z, float degrees) {
    float h = degrees * 3.14159265f / 360.0f, s = sinf(h);
    XrQuaternionf q = {x * s, y * s, z * s, cosf(h)};
    return q;
}

static void correction_file(void) {
#ifdef __ANDROID__
    FILE *f = fopen("/proc/self/cmdline", "r");
    if (f) {
        size_t n = fread(app_package, 1, sizeof(app_package) - 1, f);
        app_package[n] = 0;
        char *colon = strchr(app_package, ':');  // "pkg:process"
        if (colon) *colon = 0;
        fclose(f);
    }
    snprintf(correction_path, sizeof(correction_path), "/sdcard/Android/data/%s/files/nicetouch-mxink-pose.txt",
             app_package);
#else
    snprintf(correction_path, sizeof(correction_path), "/tmp/nicetouch-mxink-pose.txt");
#endif
    LOG("stylus pose correction file: %s", correction_path);
}

// Under lock.
static void read_correction(void) {
    double now = monotonic();
    if (now < next_correction_read) return;
    next_correction_read = now + 0.5;
    if (!*correction_path) correction_file();
    float pitch = 0, yaw = 0, roll = 0, x = 0, y = 0, z = 0;
    FILE *f = fopen(correction_path, "r");
    int found = f && fscanf(f, "%f %f %f %f %f %f", &pitch, &yaw, &roll, &x, &y, &z) >= 1;
    if (f) fclose(f);
    const char *source = "file";
    for (size_t i = 0; !found && i < COUNT(DEFAULT_CORRECTIONS); ++i)
        if (!strcmp(app_package, DEFAULT_CORRECTIONS[i].package)) {
            pitch = DEFAULT_CORRECTIONS[i].pitch, yaw = DEFAULT_CORRECTIONS[i].yaw, roll = DEFAULT_CORRECTIONS[i].roll;
            x = DEFAULT_CORRECTIONS[i].x, y = DEFAULT_CORRECTIONS[i].y, z = DEFAULT_CORRECTIONS[i].z;
            found = 1;
            source = "built-in";
        }
    XrPosef c = {quat_mul(quat_mul(axis_angle(0, 1, 0, yaw), axis_angle(1, 0, 0, pitch)), axis_angle(0, 0, 1, roll)),
                 {x, y, z}};
    if (found != has_correction || memcmp(&c, &correction, sizeof(c))) {
        if (found)
            LOG("stylus pose correction (%s): pitch %.1f yaw %.1f roll %.1f, offset %.3f %.3f %.3f", source, pitch, yaw,
                roll, x, y, z);
        else LOG("stylus pose correction: none");
    }
    has_correction = found;
    correction = c;
}

static int is_pose_space(XrSpace space) {
    for (int i = 0; i < pose_space_count; ++i)
        if (pose_spaces[i] == space) return 1;
    return 0;
}

static void correct_location(XrPosef *pose) {
    XrVector3f t = quat_rotate(pose->orientation, correction.position);
    pose->position.x += t.x;
    pose->position.y += t.y;
    pose->position.z += t.z;
    pose->orientation = quat_mul(pose->orientation, correction.orientation);
}

// ---------------------------------------------------------------- stylus -> Touch bindings

// stylus component -> Touch component, after /user/hand/<left|right>/
static const char *const MX_INK_COMMON[][2] = {
    {"input/tip_logitech/force", "input/trigger/value"},
    {"input/cluster_middle_logitech/force", "input/squeeze/value"},
    // The stylus's poses all run along the pen (the Touch aim pose here: origin at the tip, what SteamVR's laser
    // follows). Apps may expect a different orientation for grip/aim: see the pose correction below.
    {"input/grip/pose", "input/aim/pose"},
    {"input/aim/pose", "input/aim/pose"},
    {"input/tip_logitech/pose", "input/aim/pose"},
    {"output/haptic", "output/haptic"},
};
static const char *const MX_INK_RIGHT[][2] = {
    {"input/cluster_front_logitech/click", "input/a/click"},
    {"input/cluster_back_logitech/click", "input/b/click"},
    {"input/system/click", "input/system/click"},
};

static XrActionSuggestedBinding *stylus_bindings, *app_touch;  // translated stylus bindings; the app's Touch ones
static uint32_t stylus_count, app_touch_count;
static int stylus_hands;  // 2 (right) once the stylus profile has right-hand bindings, else 0

static void reset_bindings(void) {
    pose_action_count = pose_space_count = 0;
    free(stylus_bindings);
    free(app_touch);
    stylus_bindings = app_touch = NULL;
    stylus_count = app_touch_count = 0;
    stylus_hands = 0;
}

static const char *map_component(const char *component, const char *const (*map)[2], size_t n) {
    for (size_t i = 0; i < n; ++i)
        if (!strcmp(component, map[i][0])) return map[i][1];
    return NULL;
}

// "/user/hand/right/input/a/click" -> 2 (right), 1 (left), 0 (anything else)
static int hand_of(const char *path) {
    if (!strncmp(path, "/user/hand/left/", 16)) return 1;
    if (!strncmp(path, "/user/hand/right/", 17)) return 2;
    return 0;
}

static int path_name(XrInstance instance, XrPath path, char *out, uint32_t size) {
    uint32_t written = 0;
    return path && XR_SUCCEEDED(to_string(instance, path, size, &written, out));
}

// The translated stylus bindings plus the app's Touch bindings for the other hand, as one Touch suggestion.
static XrResult suggest_merged(XrInstance instance, const XrInteractionProfileSuggestedBinding *base) {
    XrPath touch;
    if (XR_FAILED(to_path(instance, TOUCH_PROFILE, &touch))) return XR_ERROR_PATH_UNSUPPORTED;
    XrActionSuggestedBinding *b = calloc(stylus_count + app_touch_count + 1, sizeof(*b));
    if (!b) return XR_ERROR_OUT_OF_MEMORY;
    uint32_t n = 0, skipped = 0;
    for (uint32_t i = 0; i < app_touch_count; ++i) {
        char path[XR_MAX_PATH_LENGTH];
        if (path_name(instance, app_touch[i].binding, path, sizeof(path)) && (hand_of(path) & stylus_hands)) {
            ++skipped;  // that hand is the stylus
            continue;
        }
        b[n++] = app_touch[i];
    }
    for (uint32_t i = 0; i < stylus_count; ++i) b[n++] = stylus_bindings[i];
    XrInteractionProfileSuggestedBinding merged = *base;
    merged.type = XR_TYPE_INTERACTION_PROFILE_SUGGESTED_BINDING;
    merged.next = NULL;
    merged.interactionProfile = touch;
    merged.countSuggestedBindings = n;
    merged.suggestedBindings = b;
    XrResult r = next_suggest(instance, &merged);
    free(b);
    LOG("oculus/touch_controller <- %u stylus + %u Touch bindings (%u Touch bindings on the stylus hand left out): %d",
        stylus_count, app_touch_count - skipped, skipped, r);
    return r;
}

// The app's suggestion for the stylus profile: translate it to Touch components and suggest the merge.
static XrResult suggest_stylus(XrInstance instance, const XrInteractionProfileSuggestedBinding *suggested) {
    uint32_t total = suggested->countSuggestedBindings, n = 0, dropped = 0, left = 0;
    pose_action_count = 0;  // the latest stylus suggestion's grip/aim actions
    XrActionSuggestedBinding *b = calloc(total ? total : 1, sizeof(*b));
    if (!b) return XR_ERROR_OUT_OF_MEMORY;
    int hands = 0;
    for (uint32_t i = 0; i < total; ++i) {
        char path[XR_MAX_PATH_LENGTH] = "?", mapped[XR_MAX_PATH_LENGTH];
        const char *to = NULL;
        int hand = 0;
        if (path_name(instance, suggested->suggestedBindings[i].binding, path, sizeof(path)) && (hand = hand_of(path))) {
            if (hand == 1) {  // the left hand is a Touch controller
                ++left;
                continue;
            }
            const char *component = path + 17;
            to = map_component(component, MX_INK_COMMON, COUNT(MX_INK_COMMON));
            if (!to) to = map_component(component, MX_INK_RIGHT, COUNT(MX_INK_RIGHT));
        }
        XrPath touch_path;
        if (!to ||
            snprintf(mapped, sizeof(mapped), "/user/hand/right/%s", to) >= (int)sizeof(mapped) ||
            XR_FAILED(to_path(instance, mapped, &touch_path))) {
            if (dropped++ < 8) LOG("no Touch component for %s; its action stays idle", path);
            continue;
        }
        b[n] = suggested->suggestedBindings[i];
        b[n++].binding = touch_path;
        hands |= hand;
        if ((!strcmp(path + 17, "input/grip/pose") || !strcmp(path + 17, "input/aim/pose")) &&
            pose_action_count < MAX_POSE_ACTIONS)
            pose_actions[pose_action_count++] = suggested->suggestedBindings[i].action;
    }
    if (!n) {
        free(b);
        return XR_ERROR_PATH_UNSUPPORTED;
    }
    free(stylus_bindings);
    stylus_bindings = b;
    stylus_count = n;
    stylus_hands = hands;
    LOG("%s: %u right-hand bindings translated to Touch components, %u not emulated, %u left-hand ones ignored",
        MX_INK_PROFILE, n, dropped, left);
    return suggest_merged(instance, suggested);
}

// The app's own Touch suggestion: kept for the merge, then suggested merged once there are stylus bindings.
static XrResult suggest_touch(XrInstance instance, const XrInteractionProfileSuggestedBinding *suggested) {
    uint32_t n = suggested->countSuggestedBindings;
    XrActionSuggestedBinding *copy = calloc(n ? n : 1, sizeof(*copy));
    if (!copy) return XR_ERROR_OUT_OF_MEMORY;
    if (n) memcpy(copy, suggested->suggestedBindings, n * sizeof(*copy));
    free(app_touch);
    app_touch = copy;
    app_touch_count = n;
    return stylus_count ? suggest_merged(instance, suggested) : next_suggest(instance, suggested);
}

// ---------------------------------------------------------------- hooks

static XRAPI_ATTR XrResult XRAPI_CALL hook_xrSuggestInteractionProfileBindings(XrInstance instance,
        const XrInteractionProfileSuggestedBinding *suggested) {
    char profile[XR_MAX_PATH_LENGTH];
    if (instance != active || !suggested ||
        !path_name(instance, suggested->interactionProfile, profile, sizeof(profile)))
        return next_suggest(instance, suggested);
    pthread_mutex_lock(&lock);
    XrResult r = !strcmp(profile, MX_INK_PROFILE) ? suggest_stylus(instance, suggested)
               : !strcmp(profile, TOUCH_PROFILE)  ? suggest_touch(instance, suggested)
                                                  : next_suggest(instance, suggested);
    pthread_mutex_unlock(&lock);
    return r;
}

static XRAPI_ATTR XrResult XRAPI_CALL hook_xrGetCurrentInteractionProfile(XrSession session, XrPath user,
        XrInteractionProfileState *state) {
    XrResult r = next_current(session, user, state);
    if (XR_FAILED(r) || !state || !state->interactionProfile || !active) return r;
    pthread_mutex_lock(&lock);
    int hands = stylus_hands;
    pthread_mutex_unlock(&lock);
    char who[XR_MAX_PATH_LENGTH], name[XR_MAX_PATH_LENGTH];
    if (!hands || !path_name(active, user, who, sizeof(who)) ||
        !path_name(active, state->interactionProfile, name, sizeof(name)))
        return r;
    int hand = !strcmp(who, "/user/hand/left") ? 1 : !strcmp(who, "/user/hand/right") ? 2 : 0;
    // only a hand the runtime has a Touch-like controller on (SteamVR may report its own profiles for it)
    if (!(hand & hands) || (strcmp(name, TOUCH_PROFILE) && !strstr(name, "/valve/") && !strstr(name, "/khr/generic")))
        return r;
    XrPath stylus;
    if (XR_SUCCEEDED(to_path(active, MX_INK_PROFILE, &stylus))) {
        static int logged;
        if (logged++ < 4) LOG("%s reported as %s (runtime: %s)", who, MX_INK_PROFILE, name);
        state->interactionProfile = stylus;
    }
    return r;
}

static XRAPI_ATTR XrResult XRAPI_CALL hook_xrGetInstanceProperties(XrInstance instance,
        XrInstanceProperties *properties) {
    XrResult r = next_properties(instance, properties);
    if (XR_SUCCEEDED(r) && properties && runtime_name) {
        static int logged;
        if (logged++ < 2) LOG("runtime name %s reported as %s", properties->runtimeName, runtime_name);
        snprintf(properties->runtimeName, sizeof(properties->runtimeName), "%s", runtime_name);
    }
    return r;
}

static XRAPI_ATTR XrResult XRAPI_CALL hook_xrCreateActionSpace(XrSession session,
        const XrActionSpaceCreateInfo *info, XrSpace *space) {
    XrResult r = next_create_space(session, info, space);
    if (XR_FAILED(r) || !info || !space) return r;
    // Apps use one pose action for both hands (a space per subaction path): only the right hand is the stylus.
    char who[XR_MAX_PATH_LENGTH];
    if (!path_name(active, info->subactionPath, who, sizeof(who)) || strcmp(who, "/user/hand/right")) return r;
    pthread_mutex_lock(&lock);
    for (int i = 0; i < pose_action_count; ++i)
        if (pose_actions[i] == info->action && pose_space_count < MAX_POSE_SPACES) {
            pose_spaces[pose_space_count++] = *space;
            if (pose_space_count == 1) read_correction();
            break;
        }
    pthread_mutex_unlock(&lock);
    return r;
}

static XRAPI_ATTR XrResult XRAPI_CALL hook_xrDestroySpace(XrSpace space) {
    pthread_mutex_lock(&lock);
    for (int i = 0; i < pose_space_count; ++i)
        if (pose_spaces[i] == space) {
            pose_spaces[i] = pose_spaces[--pose_space_count];
            break;
        }
    pthread_mutex_unlock(&lock);
    return next_destroy_space(space);
}

static XRAPI_ATTR XrResult XRAPI_CALL hook_xrLocateSpace(XrSpace space, XrSpace base, XrTime time,
        XrSpaceLocation *location) {
    XrResult r = next_locate(space, base, time, location);
    if (XR_FAILED(r) || !location || !pose_space_count) return r;
    pthread_mutex_lock(&lock);
    if (is_pose_space(space) && !is_pose_space(base)) {
        read_correction();
        if (has_correction) correct_location(&location->pose);
    }
    pthread_mutex_unlock(&lock);
    return r;
}

static XrResult locate_spaces(PFN_xrLocateSpaces next, XrSession session, const XrSpacesLocateInfo *info,
        XrSpaceLocations *locations) {
    XrResult r = next(session, info, locations);
    if (XR_FAILED(r) || !info || !locations || !pose_space_count) return r;
    pthread_mutex_lock(&lock);
    if (!is_pose_space(info->baseSpace)) {
        read_correction();
        for (uint32_t i = 0; has_correction && i < info->spaceCount && i < locations->locationCount; ++i)
            if (is_pose_space(info->spaces[i])) correct_location(&locations->locations[i].pose);
    }
    pthread_mutex_unlock(&lock);
    return r;
}
static XRAPI_ATTR XrResult XRAPI_CALL hook_xrLocateSpaces(XrSession session, const XrSpacesLocateInfo *info,
        XrSpaceLocations *locations) {
    return locate_spaces(next_locate_spaces, session, info, locations);
}
static XRAPI_ATTR XrResult XRAPI_CALL hook_xrLocateSpacesKHR(XrSession session, const XrSpacesLocateInfo *info,
        XrSpaceLocations *locations) {
    return locate_spaces(next_locate_spaces_khr, session, info, locations);
}

static XRAPI_ATTR XrResult XRAPI_CALL hook_xrDestroyInstance(XrInstance instance) {
    if (instance == active) {
        pthread_mutex_lock(&lock);
        reset_bindings();
        active = XR_NULL_HANDLE;
        pthread_mutex_unlock(&lock);
    }
    return next_destroy(instance);
}

static XRAPI_ATTR XrResult XRAPI_CALL layer_gipa(XrInstance instance, const char *name, PFN_xrVoidFunction *function) {
    if (!name || !function) return XR_ERROR_VALIDATION_FAILURE;
    if (!strcmp(name, "xrGetInstanceProcAddr")) {
        *function = (PFN_xrVoidFunction)layer_gipa;
        return XR_SUCCESS;
    }
    // The loader looks functions up before any instance exists (the next layer isn't known until
    // xrCreateApiLayerInstance); the layer has nothing of its own to offer there.
    if (!next_gipa) {
        *function = NULL;
        return XR_ERROR_FUNCTION_UNSUPPORTED;
    }
    XrResult r = next_gipa(instance, name, function);
    if (XR_SUCCEEDED(r) && instance && runtime_name && !strcmp(name, "xrGetInstanceProperties")) {
        next_properties = (PFN_xrGetInstanceProperties)*function;
        *function = (PFN_xrVoidFunction)hook_xrGetInstanceProperties;
        return r;
    }
    if (XR_FAILED(r) || !instance || instance != active) return r;
    if (!strcmp(name, "xrDestroyInstance")) *function = (PFN_xrVoidFunction)hook_xrDestroyInstance;
    else if (!strcmp(name, "xrSuggestInteractionProfileBindings"))
        *function = (PFN_xrVoidFunction)hook_xrSuggestInteractionProfileBindings;
    else if (!strcmp(name, "xrGetCurrentInteractionProfile"))
        *function = (PFN_xrVoidFunction)hook_xrGetCurrentInteractionProfile;
    else if (!strcmp(name, "xrCreateActionSpace")) {
        next_create_space = (PFN_xrCreateActionSpace)*function;
        *function = (PFN_xrVoidFunction)hook_xrCreateActionSpace;
    } else if (!strcmp(name, "xrDestroySpace")) {
        next_destroy_space = (PFN_xrDestroySpace)*function;
        *function = (PFN_xrVoidFunction)hook_xrDestroySpace;
    } else if (!strcmp(name, "xrLocateSpace")) {
        next_locate = (PFN_xrLocateSpace)*function;
        *function = (PFN_xrVoidFunction)hook_xrLocateSpace;
    } else if (!strcmp(name, "xrLocateSpaces")) {
        next_locate_spaces = (PFN_xrLocateSpaces)*function;
        *function = (PFN_xrVoidFunction)hook_xrLocateSpaces;
    } else if (!strcmp(name, "xrLocateSpacesKHR")) {
        next_locate_spaces_khr = (PFN_xrLocateSpaces)*function;
        *function = (PFN_xrVoidFunction)hook_xrLocateSpacesKHR;
    }
    return r;
}

static XRAPI_ATTR XrResult XRAPI_CALL layer_create(const XrInstanceCreateInfo *info,
        const XrApiLayerCreateInfo *layer_info, XrInstance *instance) {
    if (!info || !layer_info || !layer_info->nextInfo || !instance) return XR_ERROR_INITIALIZATION_FAILED;
    const XrApiLayerNextInfo *next = layer_info->nextInfo;
    next_gipa = next->nextGetInstanceProcAddr;
    const char *name = getenv("NICETOUCH_XR_RUNTIME_NAME");
    runtime_name = name && *name ? name : NULL;
    if (runtime_name) LOG("reporting the runtime as %s (NICETOUCH_XR_RUNTIME_NAME)", runtime_name);

    // the runtime doesn't know the extension: take it out of the request
    uint32_t count = info->enabledExtensionCount, kept = 0;
    const char **names = calloc(count ? count : 1, sizeof(*names));
    if (!names) return XR_ERROR_OUT_OF_MEMORY;
    int enabled = 0;
    for (uint32_t i = 0; i < count; ++i) {
        if (!strcmp(info->enabledExtensionNames[i], MX_INK_EXTENSION)) enabled = 1;
        else names[kept++] = info->enabledExtensionNames[i];
    }
    XrInstanceCreateInfo copy = *info;
    copy.enabledExtensionCount = kept;
    copy.enabledExtensionNames = names;
    XrApiLayerCreateInfo down = *layer_info;
    down.nextInfo = next->next;
    XrResult r = next->nextCreateApiLayerInstance(&copy, &down, instance);
    free(names);
    if (XR_FAILED(r) || !enabled) return r;

    pthread_mutex_lock(&lock);
    reset_bindings();
    int ok = XR_SUCCEEDED(next_gipa(*instance, "xrDestroyInstance", (PFN_xrVoidFunction *)&next_destroy)) &&
             XR_SUCCEEDED(next_gipa(*instance, "xrSuggestInteractionProfileBindings",
                                    (PFN_xrVoidFunction *)&next_suggest)) &&
             XR_SUCCEEDED(next_gipa(*instance, "xrGetCurrentInteractionProfile", (PFN_xrVoidFunction *)&next_current)) &&
             XR_SUCCEEDED(next_gipa(*instance, "xrPathToString", (PFN_xrVoidFunction *)&to_string)) &&
             XR_SUCCEEDED(next_gipa(*instance, "xrStringToPath", (PFN_xrVoidFunction *)&to_path));
    active = ok ? *instance : XR_NULL_HANDLE;
    pthread_mutex_unlock(&lock);
    LOG(ok ? "the app enabled %s: emulated on oculus/touch_controller" : "%s: the runtime lacks core functions",
        MX_INK_EXTENSION);
    return r;
}

EXPORT XRAPI_ATTR XrResult XRAPI_CALL xrNegotiateLoaderApiLayerInterface(const XrNegotiateLoaderInfo *loader,
        const char *layer_name, XrNegotiateApiLayerRequest *request) {
    if (!loader || !request || loader->structType != XR_LOADER_INTERFACE_STRUCT_LOADER_INFO ||
        request->structType != XR_LOADER_INTERFACE_STRUCT_API_LAYER_REQUEST ||
        loader->minInterfaceVersion > XR_CURRENT_LOADER_API_LAYER_VERSION ||
        loader->maxInterfaceVersion < XR_CURRENT_LOADER_API_LAYER_VERSION ||
        (layer_name && strcmp(layer_name, LAYER_NAME)))
        return XR_ERROR_INITIALIZATION_FAILED;
    XrVersion api = XR_CURRENT_API_VERSION;
    if (api > loader->maxApiVersion) api = loader->maxApiVersion;
    if (api < loader->minApiVersion) return XR_ERROR_INITIALIZATION_FAILED;
    request->layerInterfaceVersion = XR_CURRENT_LOADER_API_LAYER_VERSION;
    request->layerApiVersion = api;
    request->getInstanceProcAddr = layer_gipa;
    request->createApiLayerInstance = layer_create;
    return XR_SUCCESS;
}
