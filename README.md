# hyprscope

Hyprland plugin for center-locked screen zoom with free pointer movement (absolute and relative input untouched). Always resets zoom to `1.0` on plugin load.

## Installation

### Via `hyprpm`
```bash
hyprpm add https://github.com/<your-user>/hyprscope
hyprpm enable hyprscope
```

### Manual build
```bash
make
hyprctl plugin load /path/to/hyprscope/hyprscope.so
```

## Configuration

### `hyprland.conf`
```ini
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
```

### `hyprland.lua`
Set `binds = { scroll_event_delay = 0 }` in `hl.config` so Hyprland does not pass rapid scroll ticks (within its 300ms default delay) straight to apps, and `return` the result from `zoom_in`/`zoom_out` so `consume_scroll` controls `pass_event`.

```lua
hl.plugin.load("/path/to/hyprscope/hyprscope.so")

hl.bind("ALT + mouse:276",         function() if hl.plugin.hyprscope then hl.plugin.hyprscope.toggle(2.0) end end)
hl.bind("SHIFT + ALT + mouse:276", function() if hl.plugin.hyprscope then hl.plugin.hyprscope.toggle(1.85) end end)
hl.bind("ALT + mouse_down",        function() if hl.plugin.hyprscope then return hl.plugin.hyprscope.zoom_out(1.5) end end)
hl.bind("ALT + mouse_up",          function() if hl.plugin.hyprscope then return hl.plugin.hyprscope.zoom_in(1.5) end end)
hl.bind("CTRL + mouse:276",        function() if hl.plugin.hyprscope then hl.plugin.hyprscope.reset() end end)
hl.bind("CTRL + mouse_down",       function() if hl.plugin.hyprscope then return hl.plugin.hyprscope.zoom_out(1.5) end end)
hl.bind("CTRL + mouse_up",         function() if hl.plugin.hyprscope then return hl.plugin.hyprscope.zoom_in(1.5) end end)
hl.bind("SUPER + Y",               function() if hl.plugin.hyprscope then hl.plugin.hyprscope.toggle_lock() end end)
```

## Dispatchers (`hyprland.conf` / `hyprctl dispatch`)

- `hyprscope:in [delta]` — zoom in by `delta` (defaults to `step`, respects `step_cooldown_ms`)
- `hyprscope:out [delta]` — zoom out by `delta` (defaults to `step`, respects `step_cooldown_ms`)
- `hyprscope:set <factor>` — set exact zoom factor
- `hyprscope:toggle [factor]` — resets all monitors to `1.0` if any monitor has zoom `> 1.05`, otherwise applies `factor` (or last used / `default_toggle_zoom`)
- `hyprscope:reset` — reset zoom to `1.0` on all monitors
- `hyprscope:toggle_lock` — toggle between center-locked zoom and Hyprland's native cursor-following zoom
