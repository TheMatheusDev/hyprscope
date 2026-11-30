#include <algorithm>
#include <chrono>
#include <cmath>
#include <optional>
#include <ranges>
#include <stdexcept>
#include <string>
#include <unordered_map>
#include <vector>

#include <dlfcn.h>
#include <drm_mode.h>
#include <xf86drmMode.h>

#include <aquamarine/backend/DRM.hpp>
#include <aquamarine/backend/drm/Atomic.hpp>
#include <hyprland/src/config/values/types/BoolValue.hpp>
#include <hyprland/src/config/values/types/FloatValue.hpp>
#include <hyprland/src/config/values/types/IntValue.hpp>
#include <hyprland/src/output/Monitor.hpp>
#include <hyprland/src/output/MonitorZoomController.hpp>
#include <hyprland/src/plugins/PluginAPI.hpp>
#include <hyprland/src/pointer/PointerManager.hpp>
#include <hyprland/src/render/Context.hpp>
#include <hyprland/src/render/Renderer.hpp>
#include <hyprland/src/state/MonitorState.hpp>
#include <hyprutils/string/Numeric.hpp>

extern "C" {
#include <lua.h>
}

inline HANDLE                                PHANDLE             = nullptr;
inline CFunctionHook*                        g_pApplyZoomHook    = nullptr;
inline CFunctionHook*                        g_pPlanePropsHook   = nullptr;
inline bool                                  g_planePropsHooked  = false;
inline bool                                  g_planePropsMissing = false;

inline SP<Config::Values::CFloatValue>       g_cfgMinZoom;
inline SP<Config::Values::CFloatValue>       g_cfgMaxZoom;
inline SP<Config::Values::CFloatValue>       g_cfgStep;
inline SP<Config::Values::CFloatValue>       g_cfgDefaultToggle;
inline SP<Config::Values::CIntValue>         g_cfgStepCooldownMs;
inline SP<Config::Values::CBoolValue>        g_cfgAnimate;
inline SP<Config::Values::CBoolValue>        g_cfgConsumeScroll;
inline SP<Config::Values::CBoolValue>        g_cfgExcludeFromCapture;

struct SHwZoomCache {
    int   fbW           = 0;
    int   fbH           = 0;
    float knownGoodZoom = 1.0F;
    float hwMaxZoom     = 1.0F;
    bool  hwMaxKnown    = false;
};

inline std::vector<MONITORID>                   g_centerLockedMonitors;
inline std::unordered_map<MONITORID, float>     g_lastToggleZoom;
inline std::unordered_map<uint32_t, SHwZoomCache> g_hwZoomCache;
inline std::unordered_map<uint32_t, MONITORID>  g_crtcToMonitor;
inline bool                                     g_centerLockEnabled = true;
inline std::chrono::steady_clock::time_point    g_lastStepTime{};

constexpr float                                 ZOOM_EPSILON            = 1.0001F;
constexpr float                                 TOGGLE_ACTIVE_THRESHOLD = 1.05F;
constexpr const char*                           PLANE_PROPS_SYMBOL =
    "_ZN10Aquamarine17CDRMAtomicRequest10planePropsEN9Hyprutils6Memory14CSharedPointerINS_9SDRMPlaneEEENS3_INS_6CDRMFBEEEjNS1_4Math8Vector2DENS_17eOutputColorRangeE";

using OrigApplyZoomTransformFn = void (*)(void*, Render::CRenderContext&, Hyprutils::Math::CBox&);
using OrigPlanePropsFn         = void (*)(Aquamarine::CDRMAtomicRequest*, Hyprutils::Memory::CSharedPointer<Aquamarine::SDRMPlane>,
                                          Hyprutils::Memory::CSharedPointer<Aquamarine::CDRMFB>, uint32_t, Hyprutils::Math::Vector2D, Aquamarine::eOutputColorRange);

static bool isCenterLocked(MONITORID id) {
    return std::ranges::contains(g_centerLockedMonitors, id);
}

static void markCenterLocked(MONITORID id) {
    if (!isCenterLocked(id))
        g_centerLockedMonitors.push_back(id);
}

static void unmarkCenterLocked(MONITORID id) {
    std::erase(g_centerLockedMonitors, id);
}

struct SDrmSrcRect {
    uint64_t srcX = 0;
    uint64_t srcY = 0;
    uint64_t srcW = 0;
    uint64_t srcH = 0;
};

static SDrmSrcRect computeCenterSrcRect(double fbW, double fbH, float zoom) {
    const double srcW   = std::max(1.0, fbW / static_cast<double>(zoom));
    const double srcH   = std::max(1.0, fbH / static_cast<double>(zoom));
    const double srcX   = std::max(0.0, (fbW - srcW) * 0.5);
    const double srcY   = std::max(0.0, (fbH - srcH) * 0.5);
    const auto   toFp16 = [](double v) -> uint64_t { return static_cast<uint64_t>(std::llround(std::max(0.0, v) * 65536.0)); };

    return {
        .srcX = toFp16(srcX),
        .srcY = toFp16(srcY),
        .srcW = std::max<uint64_t>(65536ULL, toFp16(srcW)),
        .srcH = std::max<uint64_t>(65536ULL, toFp16(srcH)),
    };
}

static PHLMONITOR findMonitorForCrtc(int drmFD, uint32_t crtcID) {
    const auto& monitors = State::monitorState()->monitors();
    if (const auto it = g_crtcToMonitor.find(crtcID); it != g_crtcToMonitor.end()) {
        for (const auto& m : monitors) {
            if (m && m->m_id == it->second)
                return m;
        }
        g_crtcToMonitor.erase(it);
    }

    for (const auto& m : monitors) {
        if (!m || !m->m_output)
            continue;
        auto* drmOut = dynamic_cast<Aquamarine::CDRMOutput*>(m->m_output.get());
        if (!drmOut)
            continue;
        const int connID = drmOut->getConnectorID();
        if (connID <= 0)
            continue;
        drmModeConnector* conn = drmModeGetConnectorCurrent(drmFD, static_cast<uint32_t>(connID));
        if (!conn)
            continue;
        const uint32_t encID = conn->encoder_id;
        drmModeFreeConnector(conn);
        if (!encID)
            continue;
        drmModeEncoder* enc = drmModeGetEncoder(drmFD, encID);
        if (!enc)
            continue;
        const uint32_t encCrtcID = enc->crtc_id;
        drmModeFreeEncoder(enc);
        if (encCrtcID == crtcID) {
            g_crtcToMonitor[crtcID] = m->m_id;
            return m;
        }
    }

    return nullptr;
}

static bool testPlaneCrop(int drmFD, const Hyprutils::Memory::CSharedPointer<Aquamarine::SDRMPlane>& plane,
                          const Hyprutils::Memory::CSharedPointer<Aquamarine::CDRMFB>& fb, uint32_t crtc, float zoom) {
    drmModeAtomicReq* testReq = drmModeAtomicAlloc();
    if (!testReq)
        return false;

    const auto buf = fb->buffer.lock();
    if (!buf) {
        drmModeAtomicFree(testReq);
        return false;
    }

    const auto        fbW  = static_cast<uint64_t>(buf->size.x);
    const auto        fbH  = static_cast<uint64_t>(buf->size.y);
    const SDrmSrcRect rect = computeCenterSrcRect(static_cast<double>(fbW), static_cast<double>(fbH), zoom);

    bool              added = true;
    added                   = added && drmModeAtomicAddProperty(testReq, plane->id, plane->props.values.fb_id, fb->id) >= 0;
    added                   = added && drmModeAtomicAddProperty(testReq, plane->id, plane->props.values.crtc_id, crtc) >= 0;
    added                   = added && drmModeAtomicAddProperty(testReq, plane->id, plane->props.values.crtc_x, 0) >= 0;
    added                   = added && drmModeAtomicAddProperty(testReq, plane->id, plane->props.values.crtc_y, 0) >= 0;
    added                   = added && drmModeAtomicAddProperty(testReq, plane->id, plane->props.values.crtc_w, fbW) >= 0;
    added                   = added && drmModeAtomicAddProperty(testReq, plane->id, plane->props.values.crtc_h, fbH) >= 0;
    added                   = added && drmModeAtomicAddProperty(testReq, plane->id, plane->props.values.src_x, rect.srcX) >= 0;
    added                   = added && drmModeAtomicAddProperty(testReq, plane->id, plane->props.values.src_y, rect.srcY) >= 0;
    added                   = added && drmModeAtomicAddProperty(testReq, plane->id, plane->props.values.src_w, rect.srcW) >= 0;
    added                   = added && drmModeAtomicAddProperty(testReq, plane->id, plane->props.values.src_h, rect.srcH) >= 0;

    const bool ok = added && drmModeAtomicCommit(drmFD, testReq, DRM_MODE_ATOMIC_TEST_ONLY, nullptr) == 0;
    drmModeAtomicFree(testReq);
    return ok;
}

static float resolveClampedHwZoom(int drmFD, const Hyprutils::Memory::CSharedPointer<Aquamarine::SDRMPlane>& plane,
                                  const Hyprutils::Memory::CSharedPointer<Aquamarine::CDRMFB>& fb, uint32_t crtc, float requestedZoom) {
    const auto buf = fb->buffer.lock();
    if (!buf)
        return 1.0F;

    const int     fbW   = static_cast<int>(buf->size.x);
    const int     fbH   = static_cast<int>(buf->size.y);
    SHwZoomCache& cache = g_hwZoomCache[plane->id];
    if (cache.fbW != fbW || cache.fbH != fbH) {
        cache = SHwZoomCache{
            .fbW           = fbW,
            .fbH           = fbH,
            .knownGoodZoom = 1.0F,
            .hwMaxZoom     = 1.0F,
            .hwMaxKnown    = false,
        };
    }

    if (requestedZoom <= cache.knownGoodZoom)
        return requestedZoom;

    if (cache.hwMaxKnown)
        return std::min(requestedZoom, cache.hwMaxZoom);

    if (testPlaneCrop(drmFD, plane, fb, crtc, requestedZoom)) {
        cache.knownGoodZoom = requestedZoom;
        return requestedZoom;
    }

    float lo = cache.knownGoodZoom;
    float hi = requestedZoom;
    for (int i = 0; i < 8; ++i) {
        const float mid = (lo + hi) * 0.5F;
        if (testPlaneCrop(drmFD, plane, fb, crtc, mid))
            lo = mid;
        else
            hi = mid;
    }

    cache.knownGoodZoom = lo;
    cache.hwMaxZoom     = lo;
    cache.hwMaxKnown    = true;
    return lo;
}

static void hkPlaneProps(Aquamarine::CDRMAtomicRequest* thisptr, Hyprutils::Memory::CSharedPointer<Aquamarine::SDRMPlane> plane,
                         Hyprutils::Memory::CSharedPointer<Aquamarine::CDRMFB> fb, uint32_t crtc, Hyprutils::Math::Vector2D pos, Aquamarine::eOutputColorRange colorRange) {
    reinterpret_cast<OrigPlanePropsFn>(g_pPlanePropsHook->m_original)(thisptr, plane, fb, crtc, pos, colorRange);

    if (!g_cfgExcludeFromCapture || !g_cfgExcludeFromCapture->value() || !g_centerLockEnabled || g_centerLockedMonitors.empty())
        return;

    if (!thisptr || thisptr->failed || !plane || !fb || !fb->buffer || !crtc || plane->type != DRM_PLANE_TYPE_PRIMARY)
        return;

    const auto backend = plane->backend.lock();
    if (!backend)
        return;

    const int drmFD = backend->drmFD();
    if (drmFD < 0)
        return;

    const auto m = findMonitorForCrtc(drmFD, crtc);
    if (!m || !isCenterLocked(m->m_id) || m->m_zoomAnimProgress->value() != 1.0)
        return;

    const float zoom = m->m_cursorZoom->value();
    if (zoom <= ZOOM_EPSILON)
        return;

    const float clampedZoom = resolveClampedHwZoom(drmFD, plane, fb, crtc, zoom);
    if (clampedZoom <= ZOOM_EPSILON)
        return;

    const auto buf = fb->buffer.lock();
    if (!buf)
        return;

    const SDrmSrcRect rect = computeCenterSrcRect(buf->size.x, buf->size.y, clampedZoom);
    thisptr->add(plane->id, plane->props.values.src_x, rect.srcX);
    thisptr->add(plane->id, plane->props.values.src_y, rect.srcY);
    thisptr->add(plane->id, plane->props.values.src_w, rect.srcW);
    thisptr->add(plane->id, plane->props.values.src_h, rect.srcH);
}

static void syncPlanePropsHook() {
    const bool wantHook = g_cfgExcludeFromCapture && g_cfgExcludeFromCapture->value();
    if (wantHook) {
        if (!g_planePropsHooked && !g_planePropsMissing) {
            if (!g_pPlanePropsHook) {
                void* addr = dlsym(RTLD_DEFAULT, PLANE_PROPS_SYMBOL);
                if (!addr) {
                    g_planePropsMissing = true;
                    return;
                }
                g_pPlanePropsHook = HyprlandAPI::createFunctionHook(PHANDLE, addr, reinterpret_cast<void*>(&hkPlaneProps));
            }
            if (g_pPlanePropsHook && g_pPlanePropsHook->hook())
                g_planePropsHooked = true;
        }
    } else if (g_planePropsHooked && g_pPlanePropsHook) {
        g_pPlanePropsHook->unhook();
        g_planePropsHooked = false;
        g_hwZoomCache.clear();
        g_crtcToMonitor.clear();
    }
}

static void hkApplyZoomTransform(void* thisptr, Render::CRenderContext& ctx, Hyprutils::Math::CBox& monbox) {
    syncPlanePropsHook();

    if (!g_centerLockEnabled || g_centerLockedMonitors.empty()) {
        reinterpret_cast<OrigApplyZoomTransformFn>(g_pApplyZoomHook->m_original)(thisptr, ctx, monbox);
        return;
    }

    const auto m = ctx.m_data.pMonitor;
    if (!m || m->m_zoomAnimProgress->value() != 1.0 || !isCenterLocked(m->m_id)) {
        reinterpret_cast<OrigApplyZoomTransformFn>(g_pApplyZoomHook->m_original)(thisptr, ctx, monbox);
        return;
    }

    const float zoom = ctx.m_data.mouseZoomFactor;
    if (zoom <= ZOOM_EPSILON) {
        if (m->m_cursorZoom->goal() <= ZOOM_EPSILON)
            unmarkCenterLocked(m->m_id);
        return;
    }

    if (g_cfgExcludeFromCapture && g_cfgExcludeFromCapture->value() && g_planePropsHooked)
        return;

    const auto center = m->m_transformedSize / 2.f;
    monbox.translate(-center).scale(zoom).translate(center);
}

static PHLMONITOR getTargetMonitor() {
    return State::monitorState()->query().vec(Pointer::mgr()->untransformedPosition()).run();
}

static void applyMonitorZoom(const PHLMONITOR& m, float target) {
    const float minZoom = std::max(1.0F, g_cfgMinZoom->value());
    const float maxZoom = std::max(minZoom, g_cfgMaxZoom->value());
    target              = std::clamp(target, minZoom, maxZoom);

    const bool animate = g_cfgAnimate->value();
    if (target > ZOOM_EPSILON) {
        markCenterLocked(m->m_id);
        g_lastToggleZoom[m->m_id] = target;
    } else {
        target = 1.0F;
        if (!animate)
            unmarkCenterLocked(m->m_id);
    }

    if (animate)
        *m->m_cursorZoom = target;
    else
        m->m_cursorZoom->setValueAndWarp(target);
}

static void resetAllMonitors() {
    for (const auto& m : State::monitorState()->monitors()) {
        if (!m)
            continue;
        if (m->m_cursorZoom->goal() > ZOOM_EPSILON || m->m_cursorZoom->value() > ZOOM_EPSILON || isCenterLocked(m->m_id))
            applyMonitorZoom(m, 1.0F);
    }
}

static std::optional<float> parseOptionalFloat(const std::string& arg) {
    if (arg.empty())
        return std::nullopt;

    const auto parsed = Hyprutils::String::strToNumber<float>(arg);
    if (!parsed || !std::isfinite(*parsed))
        return std::nullopt;

    return *parsed;
}

static SDispatchResult zoomStep(std::optional<float> deltaOpt, int direction) {
    const bool passEvent  = !g_cfgConsumeScroll->value();
    const auto cooldownMs = g_cfgStepCooldownMs->value();
    const auto now        = std::chrono::steady_clock::now();
    if (cooldownMs > 0 && (now - g_lastStepTime) < std::chrono::milliseconds(cooldownMs))
        return {.passEvent = passEvent, .error = {}};
    g_lastStepTime = now;

    const auto m = getTargetMonitor();
    if (!m)
        return {.passEvent = passEvent, .success = false, .error = "hyprscope: no monitor under pointer"};

    float delta = g_cfgStep->value();
    if (deltaOpt) {
        if (*deltaOpt <= 0.0F || !std::isfinite(*deltaOpt))
            return {.passEvent = passEvent, .success = false, .error = "hyprscope: invalid zoom delta"};
        delta = *deltaOpt;
    }

    const float next = m->m_cursorZoom->goal() + (direction * delta);
    applyMonitorZoom(m, next);
    return {.passEvent = passEvent, .error = {}};
}

static SDispatchResult zoomSet(float target) {
    if (!std::isfinite(target))
        return {.success = false, .error = "hyprscope: invalid zoom factor"};

    const auto m = getTargetMonitor();
    if (!m)
        return {.success = false, .error = "hyprscope: no monitor under pointer"};

    applyMonitorZoom(m, target);
    return {};
}

static SDispatchResult zoomToggle(std::optional<float> targetOpt) {
    for (const auto& mon : State::monitorState()->monitors()) {
        if (mon && mon->m_cursorZoom->goal() > TOGGLE_ACTIVE_THRESHOLD) {
            resetAllMonitors();
            return {};
        }
    }

    const auto m = getTargetMonitor();
    if (!m)
        return {.success = false, .error = "hyprscope: no monitor under pointer"};

    float target = g_cfgDefaultToggle->value();
    if (targetOpt) {
        if (!std::isfinite(*targetOpt))
            return {.success = false, .error = "hyprscope: invalid toggle zoom factor"};
        target = *targetOpt;
    } else if (const auto it = g_lastToggleZoom.find(m->m_id); it != g_lastToggleZoom.end() && it->second > ZOOM_EPSILON) {
        target = it->second;
    }

    applyMonitorZoom(m, target);
    return {};
}

static SDispatchResult dispatchZoomStep(const std::string& arg, int direction) {
    if (arg.empty())
        return zoomStep(std::nullopt, direction);

    const auto parsed = parseOptionalFloat(arg);
    if (!parsed)
        return {.success = false, .error = "hyprscope: invalid zoom delta"};

    return zoomStep(parsed, direction);
}

static SDispatchResult dispatchZoomSet(const std::string& arg) {
    const auto parsed = parseOptionalFloat(arg);
    if (!parsed)
        return {.success = false, .error = "hyprscope: set requires a numeric zoom factor"};

    return zoomSet(*parsed);
}

static SDispatchResult dispatchZoomToggle(const std::string& arg) {
    if (arg.empty())
        return zoomToggle(std::nullopt);

    const auto parsed = parseOptionalFloat(arg);
    if (!parsed)
        return {.success = false, .error = "hyprscope: invalid toggle zoom factor"};

    return zoomToggle(parsed);
}

static SDispatchResult dispatchZoomReset(const std::string& /*arg*/) {
    resetAllMonitors();
    return {};
}

static SDispatchResult dispatchToggleLock(const std::string& /*arg*/) {
    g_centerLockEnabled = !g_centerLockEnabled;
    if (g_pHyprRenderer) {
        for (const auto& m : State::monitorState()->monitors()) {
            if (!m)
                continue;
            if (m->m_cursorZoom->value() > ZOOM_EPSILON || m->m_cursorZoom->goal() > ZOOM_EPSILON)
                g_pHyprRenderer->damageMonitor(m);
        }
    }
    return {};
}

static std::optional<float> extractLuaFloat(lua_State* L) {
    if (lua_gettop(L) < 1)
        return std::nullopt;
    if (lua_isnumber(L, 1)) {
        const float val = static_cast<float>(lua_tonumber(L, 1));
        return std::isfinite(val) ? std::optional<float>{val} : std::nullopt;
    }
    if (lua_isstring(L, 1)) {
        const char* s = lua_tostring(L, 1);
        return s ? parseOptionalFloat(s) : std::nullopt;
    }
    return std::nullopt;
}

static int pushLuaBindResult(lua_State* L, const SDispatchResult& res) {
    lua_createtable(L, 0, 1);
    lua_pushboolean(L, res.passEvent ? 1 : 0);
    lua_setfield(L, -2, "pass_event");
    return 1;
}

static int luaZoomIn(lua_State* L) {
    return pushLuaBindResult(L, zoomStep(extractLuaFloat(L), 1));
}

static int luaZoomOut(lua_State* L) {
    return pushLuaBindResult(L, zoomStep(extractLuaFloat(L), -1));
}

static int luaZoomSet(lua_State* L) {
    if (const auto val = extractLuaFloat(L))
        zoomSet(*val);
    return 0;
}

static int luaZoomToggle(lua_State* L) {
    zoomToggle(extractLuaFloat(L));
    return 0;
}

static int luaZoomReset(lua_State* /*L*/) {
    resetAllMonitors();
    return 0;
}

static int luaToggleLock(lua_State* /*L*/) {
    dispatchToggleLock("");
    return 0;
}

static void* findApplyZoomTransformAddr() {
    const auto matches = HyprlandAPI::findFunctionsByName(PHANDLE, "applyZoomTransform");
    for (const auto& match : matches) {
        if (match.demangled.contains("CMonitorZoomController::applyZoomTransform"))
            return match.address;
    }
    if (matches.size() == 1)
        return matches.front().address;
    return nullptr;
}

APICALL EXPORT std::string PLUGIN_API_VERSION() {
    return HYPRLAND_API_VERSION;
}

APICALL EXPORT PLUGIN_DESCRIPTION_INFO PLUGIN_INIT(HANDLE handle) {
    PHANDLE = handle;

    const std::string hash       = __hyprland_api_get_hash();
    const std::string clientHash = __hyprland_api_get_client_hash();
    if (hash != clientHash)
        throw std::runtime_error("[hyprscope] Version mismatch (compiled against different Hyprland headers)");

    g_cfgMinZoom        = makeShared<Config::Values::CFloatValue>("plugin:hyprscope:min_zoom", "minimum zoom factor", 1.0F, Config::Values::SFloatValueOptions{.min = 1.0F, .max = 50.0F});
    g_cfgMaxZoom        = makeShared<Config::Values::CFloatValue>("plugin:hyprscope:max_zoom", "maximum zoom factor", 10.0F, Config::Values::SFloatValueOptions{.min = 1.0F, .max = 50.0F});
    g_cfgStep           = makeShared<Config::Values::CFloatValue>("plugin:hyprscope:step", "default step for hyprscope:in/out", 0.25F, Config::Values::SFloatValueOptions{.min = 0.01F, .max = 10.0F});
    g_cfgDefaultToggle  = makeShared<Config::Values::CFloatValue>("plugin:hyprscope:default_toggle_zoom", "default zoom factor for hyprscope:toggle", 2.0F,
                                                                  Config::Values::SFloatValueOptions{.min = 1.0F, .max = 50.0F});
    g_cfgStepCooldownMs = makeShared<Config::Values::CIntValue>("plugin:hyprscope:step_cooldown_ms", "minimum milliseconds between zoom step calls", 75,
                                                                Config::Values::SIntValueOptions{.min = 0, .max = 5000});
    g_cfgAnimate            = makeShared<Config::Values::CBoolValue>("plugin:hyprscope:animate", "animate zoom transitions using zoomFactor curve", true);
    g_cfgConsumeScroll      = makeShared<Config::Values::CBoolValue>("plugin:hyprscope:consume_scroll", "consume scroll events on hyprscope:in/out instead of passing them to apps", true);
    g_cfgExcludeFromCapture = makeShared<Config::Values::CBoolValue>("plugin:hyprscope:exclude_from_capture", "use DRM primary plane crop so screen recorders do not capture zoom", false);

    HyprlandAPI::addConfigValueV2(PHANDLE, g_cfgMinZoom);
    HyprlandAPI::addConfigValueV2(PHANDLE, g_cfgMaxZoom);
    HyprlandAPI::addConfigValueV2(PHANDLE, g_cfgStep);
    HyprlandAPI::addConfigValueV2(PHANDLE, g_cfgDefaultToggle);
    HyprlandAPI::addConfigValueV2(PHANDLE, g_cfgStepCooldownMs);
    HyprlandAPI::addConfigValueV2(PHANDLE, g_cfgAnimate);
    HyprlandAPI::addConfigValueV2(PHANDLE, g_cfgConsumeScroll);
    HyprlandAPI::addConfigValueV2(PHANDLE, g_cfgExcludeFromCapture);

    // Ensure accidental restarts never stay zoomed in.
    g_centerLockedMonitors.clear();
    g_lastToggleZoom.clear();
    g_hwZoomCache.clear();
    g_crtcToMonitor.clear();
    g_planePropsHooked  = false;
    g_planePropsMissing = false;
    g_centerLockEnabled = true;
    for (const auto& m : State::monitorState()->monitors()) {
        if (m)
            m->m_cursorZoom->setValueAndWarp(1.0F);
    }

    void* targetAddr = findApplyZoomTransformAddr();
    if (!targetAddr)
        throw std::runtime_error("[hyprscope] Failed to locate CMonitorZoomController::applyZoomTransform");

    g_pApplyZoomHook = HyprlandAPI::createFunctionHook(PHANDLE, targetAddr, reinterpret_cast<void*>(&hkApplyZoomTransform));
    if (!g_pApplyZoomHook || !g_pApplyZoomHook->hook())
        throw std::runtime_error("[hyprscope] Failed to hook CMonitorZoomController::applyZoomTransform");

    HyprlandAPI::addDispatcherV2(PHANDLE, "hyprscope:in", [](std::string arg) { return dispatchZoomStep(arg, 1); });
    HyprlandAPI::addDispatcherV2(PHANDLE, "hyprscope:out", [](std::string arg) { return dispatchZoomStep(arg, -1); });
    HyprlandAPI::addDispatcherV2(PHANDLE, "hyprscope:set", [](std::string arg) { return dispatchZoomSet(arg); });
    HyprlandAPI::addDispatcherV2(PHANDLE, "hyprscope:toggle", [](std::string arg) { return dispatchZoomToggle(arg); });
    HyprlandAPI::addDispatcherV2(PHANDLE, "hyprscope:reset", [](std::string arg) { return dispatchZoomReset(arg); });
    HyprlandAPI::addDispatcherV2(PHANDLE, "hyprscope:toggle_lock", [](std::string arg) { return dispatchToggleLock(arg); });

    HyprlandAPI::addLuaFunction(PHANDLE, "hyprscope", "zoom_in", luaZoomIn);
    HyprlandAPI::addLuaFunction(PHANDLE, "hyprscope", "zoom_out", luaZoomOut);
    HyprlandAPI::addLuaFunction(PHANDLE, "hyprscope", "set", luaZoomSet);
    HyprlandAPI::addLuaFunction(PHANDLE, "hyprscope", "toggle", luaZoomToggle);
    HyprlandAPI::addLuaFunction(PHANDLE, "hyprscope", "reset", luaZoomReset);
    HyprlandAPI::addLuaFunction(PHANDLE, "hyprscope", "toggle_lock", luaToggleLock);

    return {"hyprscope", "Center-locked screen zoom with free pointer movement", "ascendent", "0.1.0"};
}

APICALL EXPORT void PLUGIN_EXIT() {
    for (const auto& m : State::monitorState()->monitors()) {
        if (m && isCenterLocked(m->m_id))
            m->m_cursorZoom->setValueAndWarp(1.0F);
    }

    g_centerLockedMonitors.clear();
    g_lastToggleZoom.clear();
    g_hwZoomCache.clear();
    g_crtcToMonitor.clear();

    if (g_pPlanePropsHook) {
        HyprlandAPI::removeFunctionHook(PHANDLE, g_pPlanePropsHook);
        g_pPlanePropsHook  = nullptr;
        g_planePropsHooked = false;
    }

    if (g_pApplyZoomHook) {
        HyprlandAPI::removeFunctionHook(PHANDLE, g_pApplyZoomHook);
        g_pApplyZoomHook = nullptr;
    }
}
