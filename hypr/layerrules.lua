-- hyprminimal: shell layers (bar, popups, notifications, OSD, launcher). No blur: every surface is solid.
-- Animations are off globally (animations.lua); no_anim keeps popups instant even if you turn them back on.
-- Loaded from ~/.config/hypr/hyprland.lua (dofile); harmless when hyprminimal isn't running.
for name, ns in pairs({ notif = "^hyprminimal-notifications$", osd = "^hyprminimal-osd$",
                        panel = "^hyprminimal-panel$" }) do
    hl.layer_rule({ name = "hyprminimal-" .. name, match = { namespace = ns }, no_anim = true })
end

-- bar popups close on a click anywhere but the popup or the bar (non_consuming: the click still
-- reaches the window). Not on focus changes: follow_mouse moves focus on mere hover.
-- Bar icons are left alone: they toggle or switch popups themselves.
-- this file's repo, wherever it was cloned (fallback: the link install.sh makes)
local HM = (os.getenv("HOME") or "") .. "/.local/share/hyprminimal"
do
    local ok, info = pcall(function() return debug.getinfo(1, "S") end)
    local src = ok and info and info.source or ""
    local dir = src:match("^@(.*)/hypr/layerrules%.lua$")
    if dir then HM = dir end
end
local CLOSE = HM .. "/bin/hyprminimal-msg panel-close"
local function inside(l, p) return p.x >= l.x and p.x < l.x + l.w and p.y >= l.y and p.y < l.y + l.h end
local function open_panel()
    for _, l in ipairs(hl.get_layers() or {}) do
        if l.namespace == "hyprminimal-panel" and l.mapped ~= false then return l end
    end
end
local function close_on_click()
    local p = hl.get_cursor_pos()
    if not p then return end
    local panel = open_panel()
    if not panel then return end                        -- the usual case: costs one layer lookup
    if inside(panel, p) then return end
    for _, l in ipairs(hl.get_layers()) do
        if l.namespace == "waybar" and inside(l, p) then return end
    end
    hl.exec_cmd(CLOSE)
end
for _, button in ipairs({ "mouse:272", "mouse:273", "mouse:274" }) do
    hl.bind(button, close_on_click, { non_consuming = true, description = "Close bar popup on outside click" })
end

-- settings window: float and centre it, like Noctalia's settings panel; no open/close animation so Super+I is instant
-- launcher "rm NAME": uninstall terminal (scripts/remove-app.sh)
hl.window_rule({ match = { class = "^hyprminimal-remove$" }, float = true, size = "820 520", center = 1 })
-- theme from Settings -> General (window border colours)
pcall(dofile, HM .. "/.generated/hypr-theme.lua")
local settings_rule = { match = { class = "^dev\\.hyprminimal\\.Settings$" }, float = true, center = 1,
                        size = "min(1280,monitor_w*0.92) min(860,monitor_h*0.9)",  -- fits scaled laptops (1280x720 at 1.5x)
                        no_anim = true, opaque = true }
hl.window_rule(settings_rule)
-- closing Settings parks it on special:hyprminimal-settings (nothing shows it); Super+I moves it back
-- (helpers/panels/settings/app.c)

return true
