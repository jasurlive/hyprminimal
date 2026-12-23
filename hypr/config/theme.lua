-- window look; colours come from the theme in Settings -> General (.generated/hypr-theme.lua)
hl.config({
    general = {
        gaps_in = 0,
        gaps_out = 0,
        border_size = 1,
        resize_on_border = true,
        allow_tearing = false,
        layout = "dwindle",
    },
    decoration = {
        rounding = 0,
        -- performance: no shadows, no translucency, no blur (each costs GPU work on every redraw)
        shadow = { enabled = false },
        active_opacity = 1.0,
        inactive_opacity = 1.0,
        fullscreen_opacity = 1.0,
        blur = { enabled = false },
    },
})
