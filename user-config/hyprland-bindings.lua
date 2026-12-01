-- wl-kbptr section of ~/.config/hypr/bindings.lua (Hyprland Lua config).
-- Copy into that file; it needs Omarchy's `o.bind` helper.

-- Mouseless pointer (wl-kbptr, built from ~/src/wl-kbptr)
o.bind("CTRL + NTILDE", "Keyboard pointer", "wl-kbptr -o modes=bisect,click")
o.bind("SUPER + NTILDE", "Keyboard scroll", "wl-kbptr-hypr-active-win -o modes=scroll,click")
o.bind("CTRL + SHIFT + NTILDE", "Keyboard drag", "wl-kbptr -o modes=bisect --drag")

-- Key mode for wl-kbptr (enabled by `hypr_submap=wl-kbptr` in its config).
-- wl-kbptr enters it on start and leaves on exit; its overlay never takes
-- keyboard focus, so browser popups/dropdowns stay open. Each key is swallowed
-- and forwarded as a `custom>>wl-kbptr:<keysym>` event. Escape also resets the
-- mode itself, so it can never get stuck even if wl-kbptr dies.
hl.define_submap("wl-kbptr", function()
  local keys = { "Return", "KP_Enter", "space", "BackSpace",
    "ntilde", "semicolon", "comma", "period", "slash", "minus" }
  for c in ("abcdefghijklmnopqrstuvwxyz"):gmatch(".") do keys[#keys + 1] = c end
  for d = 0, 9 do keys[#keys + 1] = tostring(d) end
  for _, k in ipairs(keys) do
    hl.bind(k, hl.dsp.event("wl-kbptr:" .. k), { ignore_mods = true })
  end
  hl.bind("Escape", function()
    hl.dispatch(hl.dsp.event("wl-kbptr:Escape"))
    hl.dispatch(hl.dsp.submap("reset"))
  end, { ignore_mods = true })
  -- Swallow everything else so stray keys don't reach the window below.
  hl.bind("catchall", hl.dsp.no_op())
end)
