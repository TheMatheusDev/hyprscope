# hyprscope

Hyprland plugin for center-locked screen zoom with free pointer movement. Unlike Hyprland's native cursor zoom, the viewport stays anchored to the monitor center while absolute and relative pointer input remain untouched—useful for games, precision work, and inspection.

## Features

- **Center-locked zoom** — zooms around the center of the monitor under the pointer without panning with cursor movement.
- **Native input preserved** — leaves absolute and relative pointer input unmodified.
- **Per-monitor toggle memory** — `toggle` remembers the last zoom level per monitor and resets all monitors to `1.0` when active.
- **Safe lifecycle** — resets zoom to `1.0` on plugin load and unload.
- **Scroll consumption toggle** — optionally blocks `mouse_up`/`mouse_down` zoom binds from leaking scroll events to games/apps (`consume_scroll`).
- **Dual API** — supports both `hyprland.conf` dispatchers (`hyprscope:*`) and `hyprland.lua` (`hl.plugin.hyprscope.*`).

## Installation

### Via `hyprpm`
```bash
hyprpm add https://github.com/TheMatheusDev/hyprscope
hyprpm enable hyprscope
```

### Manual build
Requires Hyprland headers (`pkg-config hyprland`, or headers cached by `hyprpm`).

```bash
make
hyprctl plugin load /path/to/hyprscope/hyprscope.so
```

To reload after rebuilding a manually installed `.so`:
```bash
make
cp hyprscope.so /path/to/hyprscope.so.tmp && mv -f /path/to/hyprscope.so.tmp /path/to/hyprscope.so
hyprctl plugin unload /path/to/hyprscope.so
hyprctl plugin load /path/to/hyprscope.so
hyprctl reload
```

## Configuration

### Options (`plugin:hyprscope:*`)

| Option | Type | Default | Range | Description |
| --- | --- | --- | --- | --- |
| `min_zoom` | `float` | `1.0` | `1.0`–`50.0` | Minimum allowed zoom factor |
| `max_zoom` | `float` | `10.0` | `1.0`–`50.0` | Maximum allowed zoom factor |
| `step` | `float` | `0.25` | `0.01`–`10.0` | Default delta for `in`/`out` (`zoom_in`/`zoom_out`) |
| `default_toggle_zoom` | `float` | `2.0` | `1.0`–`50.0` | Fallback zoom factor for `toggle` when no previous zoom is stored |
| `step_cooldown_ms` | `int` | `75` | `0`–`5000` | Minimum milliseconds between `in`/`out` zoom steps |
| `animate` | `bool` | `true` | — | Animate zoom transitions using Hyprland's `zoomFactor` curve |
| `consume_scroll` | `bool` | `true` | — | Consume scroll events on `in`/`out` instead of passing them to apps |

> **Note on `consume_scroll`:** Hyprland's `binds:scroll_event_delay` defaults to `300` ms and forwards scroll ticks received within that window directly to the active app without invoking binds. Set `scroll_event_delay = 0` so `hyprscope` receives and consumes every tick (`step_cooldown_ms` handles zoom throttling).

### `hyprland.conf`
```ini
binds {
    scroll_event_delay = 0
}

plugin {
    hyprscope {
        min_zoom = 1.0
        max_zoom = 10.0
        step = 0.25
        default_toggle_zoom = 2.0
        step_cooldown_ms = 75
        animate = true
        consume_scroll = true
    }
}

bind = ALT, mouse:276, hyprscope:toggle, 2.0
bind = ALT, mouse_up, hyprscope:in, 1.5
bind = ALT, mouse_down, hyprscope:out, 1.5
bind = CTRL, mouse:276, hyprscope:reset
bind = SUPER, Y, hyprscope:toggle_lock
```

### `hyprland.lua`
Return the result of `zoom_in`/`zoom_out` inside `hl.bind` callbacks so Hyprland receives `{ pass_event = ... }` from `consume_scroll`.

```lua
hl.plugin.load("/path/to/hyprscope/hyprscope.so")

hl.config({
    binds = {
        scroll_event_delay = 0,
    },
    plugin = {
        hyprscope = {
            min_zoom            = 1.0,
            max_zoom            = 10.0,
            step                = 0.25,
            default_toggle_zoom = 2.0,
            step_cooldown_ms    = 75,
            animate             = true,
            consume_scroll      = true,
        },
    },
})

hl.bind("ALT + mouse:276",         function() if hl.plugin.hyprscope then hl.plugin.hyprscope.toggle(2.0) end end)
hl.bind("SHIFT + ALT + mouse:276", function() if hl.plugin.hyprscope then hl.plugin.hyprscope.toggle(1.85) end end)
hl.bind("ALT + mouse_down",        function() if hl.plugin.hyprscope then return hl.plugin.hyprscope.zoom_out(1.5) end end)
hl.bind("ALT + mouse_up",          function() if hl.plugin.hyprscope then return hl.plugin.hyprscope.zoom_in(1.5) end end)
hl.bind("CTRL + mouse:276",        function() if hl.plugin.hyprscope then hl.plugin.hyprscope.reset() end end)
hl.bind("CTRL + mouse_down",       function() if hl.plugin.hyprscope then return hl.plugin.hyprscope.zoom_out(1.5) end end)
hl.bind("CTRL + mouse_up",         function() if hl.plugin.hyprscope then return hl.plugin.hyprscope.zoom_in(1.5) end end)
hl.bind("SUPER + Y",               function() if hl.plugin.hyprscope then hl.plugin.hyprscope.toggle_lock() end end)
```

## Actions

| Dispatcher (`hyprland.conf` / `hyprctl dispatch`) | Lua (`hl.plugin.hyprscope.*`) | Behavior |
| --- | --- | --- |
| `hyprscope:in [delta]` | `zoom_in([delta])` | Zoom in by `delta` (defaults to `step`, respects `step_cooldown_ms` and `consume_scroll`) |
| `hyprscope:out [delta]` | `zoom_out([delta])` | Zoom out by `delta` (defaults to `step`, respects `step_cooldown_ms` and `consume_scroll`) |
| `hyprscope:set <factor>` | `set(factor)` | Set exact zoom factor on the monitor under the pointer |
| `hyprscope:toggle [factor]` | `toggle([factor])` | Reset all monitors to `1.0` if any monitor has zoom `> 1.05`; otherwise apply `factor` (or last used / `default_toggle_zoom`) |
| `hyprscope:reset` | `reset()` | Reset zoom to `1.0` on all monitors |
| `hyprscope:toggle_lock` | `toggle_lock()` | Toggle between center-locked zoom and Hyprland's native cursor-following zoom |
