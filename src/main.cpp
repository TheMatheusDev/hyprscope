#include <algorithm>
#include <chrono>
#include <cmath>
#include <optional>
#include <ranges>
#include <stdexcept>
#include <string>
#include <unordered_map>
#include <vector>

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

inline HANDLE                                PHANDLE          = nullptr;
inline CFunctionHook*                        g_pApplyZoomHook = nullptr;

inline SP<Config::Values::CFloatValue>       g_cfgMinZoom;
inline SP<Config::Values::CFloatValue>       g_cfgMaxZoom;
inline SP<Config::Values::CFloatValue>       g_cfgStep;
inline SP<Config::Values::CFloatValue>       g_cfgDefaultToggle;
inline SP<Config::Values::CIntValue>         g_cfgStepCooldownMs;
inline SP<Config::Values::CBoolValue>        g_cfgAnimate;
inline SP<Config::Values::CBoolValue>        g_cfgConsumeScroll;

inline std::vector<MONITORID>                g_centerLockedMonitors;
inline std::unordered_map<MONITORID, float>  g_lastToggleZoom;
inline bool                                  g_centerLockEnabled = true;
inline std::chrono::steady_clock::time_point g_lastStepTime{};

constexpr float                              ZOOM_EPSILON            = 1.0001F;
constexpr float                              TOGGLE_ACTIVE_THRESHOLD = 1.05F;

using OrigApplyZoomTransformFn = void (*)(void*, Render::CRenderContext&, Hyprutils::Math::CBox&);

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

static void hkApplyZoomTransform(void* thisptr, Render::CRenderContext& ctx, Hyprutils::Math::CBox& monbox) {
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
    g_cfgAnimate        = makeShared<Config::Values::CBoolValue>("plugin:hyprscope:animate", "animate zoom transitions using zoomFactor curve", true);
    g_cfgConsumeScroll  = makeShared<Config::Values::CBoolValue>("plugin:hyprscope:consume_scroll", "consume scroll events on hyprscope:in/out instead of passing them to apps", true);

    HyprlandAPI::addConfigValueV2(PHANDLE, g_cfgMinZoom);
    HyprlandAPI::addConfigValueV2(PHANDLE, g_cfgMaxZoom);
    HyprlandAPI::addConfigValueV2(PHANDLE, g_cfgStep);
    HyprlandAPI::addConfigValueV2(PHANDLE, g_cfgDefaultToggle);
    HyprlandAPI::addConfigValueV2(PHANDLE, g_cfgStepCooldownMs);
    HyprlandAPI::addConfigValueV2(PHANDLE, g_cfgAnimate);
    HyprlandAPI::addConfigValueV2(PHANDLE, g_cfgConsumeScroll);

    // Ensure accidental restarts never stay zoomed in.
    g_centerLockedMonitors.clear();
    g_lastToggleZoom.clear();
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

    if (g_pApplyZoomHook) {
        HyprlandAPI::removeFunctionHook(PHANDLE, g_pApplyZoomHook);
        g_pApplyZoomHook = nullptr;
    }
}
