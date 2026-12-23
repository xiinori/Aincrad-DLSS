-- Aincrad DLSS companion: applies the render scale as r.ScreenPercentage.
-- The game's Engine.ini can't be written, so the render scale is set through the console instead.
-- Reads render_scale, tsr_history_100, face_motion, character_full_tick and mouse_smoothing_off from
-- AincradDLSS.ini next to the ReShade add-on, and applies the frame cap the add-on asks for (t.MaxFPS).
-- face_motion (experimental): turns on per-bone motion vectors for every skinned mesh, so animated
-- characters (faces included, when they're bone-driven) write proper motion data for DLSS/TSR.

local SCRIPT_VERSION = "0.21.2"   -- same as ADLSS_VERSION_NUMBER in the add-on (src/common.hpp)

local INI_CANDIDATES = {
    "../AincradDLSS.ini",          -- working directory is Win64\ue4ss
    "AincradDLSS.ini",
    "../../AincradDLSS.ini",
}

local NAMED_SCALES = {
    game = 0, dlaa = 100, native = 100, quality = 67, balanced = 58,
    performance = 50, ultra_performance = 33,
}

local function log(msg)
    print("[AincradDLSS] " .. msg .. "\n")
end

local function read_ini()
    for _, path in ipairs(INI_CANDIDATES) do
        local f = io.open(path, "r")
        if f then
            local text = f:read("*a")
            f:close()
            return text, path
        end
    end
    return nil, nil
end

local function parse(text)
    local cfg = { render_scale = 0, tsr_history_100 = true, enabled = true, face_motion = false, mouse_smoothing_off = true, character_full_tick = true, mip_bias = "auto",
        motion_blur = "game", motion_blur_amount = 25 }
    for line in text:gmatch("[^\r\n]+") do
        local key, value = line:match("^%s*([%w_]+)%s*=%s*([^;#]-)%s*$")
        if key then
            key = key:lower()
            value = value:lower()
            if key == "render_scale" then
                local n = NAMED_SCALES[value] or tonumber(value) or 0
                if n ~= 0 then n = math.max(33, math.min(100, n)) end
                cfg.render_scale = n
            elseif key == "tsr_history_100" then
                cfg.tsr_history_100 = (tonumber(value) or 0) ~= 0
            elseif key == "mip_bias" then
                if value == "auto" then
                    cfg.mip_bias = "auto"
                else
                    cfg.mip_bias = math.max(-2, math.min(1, tonumber(value) or -0.3))
                end
            elseif key == "face_motion" then
                cfg.face_motion = (tonumber(value) or 0) ~= 0
            elseif key == "character_full_tick" then
                cfg.character_full_tick = (tonumber(value) or 1) ~= 0
            elseif key == "motion_blur" then
                cfg.motion_blur = (value == "off" or value == "0") and "off" or ((value == "custom" or value == "reduced") and "custom" or "game")
            elseif key == "motion_blur_amount" then
                cfg.motion_blur_amount = math.max(0, math.min(100, tonumber(value) or 25))
            elseif key == "mouse_smoothing_off" then
                cfg.mouse_smoothing_off = (tonumber(value) or 1) ~= 0
            elseif key == "enabled" then
                cfg.enabled = (tonumber(value) or 1) ~= 0
            end
        end
    end
    return cfg
end

local mouse = { want_off = true, saved = nil }
local postfx = { want = {}, saved = {}, logged = false, resets = 0 }
local fulltick = { want = true, pawn = nil, saved = nil }
local pc_obj = nil      -- cached: FindFirstOf scans every object, which takes ~15 ms

-- The player controller, cached: FindFirstOf scans every object (~15 ms)
local function player_controller()
    local pc = pc_obj
    if not (pc and pc:IsValid()) then
        pc = FindFirstOf("PlayerController")
        pc_obj = pc
    end
    if pc and pc:IsValid() then return pc end
    return nil
end

local function console(cmd)
    local ksl = StaticFindObject("/Script/Engine.Default__KismetSystemLibrary")
    local pc = player_controller()
    if not ksl or not ksl:IsValid() or not pc or not pc:IsValid() then
        return false
    end
    ksl:ExecuteConsoleCommand(pc, cmd, nil)
    return true
end

local last_text = nil
local last_pc = nil
local face_motion_on = false
local aa_level_done = false

-- ---- rendering settings changed while DLSS or FSR runs ------------------------------------------
-- The game's own value is read just before we first change one, and put back when it's no longer wanted
-- (mod unticked, "Game setting", option off), so comparing with the game's TSR is a fair comparison.
local OVERRIDES = {
    "r.ScreenPercentage", "r.TSR.History.ScreenPercentage", "r.ViewTextureMipBias.Offset", "r.ViewTextureMipBias.Min",
}
local game_values = {}    -- name -> the game's own value, for the ones we have changed

local function overrides_wanted(cfg)
    if not cfg.enabled then return {} end
    local want = {}
    if cfg.render_scale > 0 then want["r.ScreenPercentage"] = cfg.render_scale end
    if cfg.tsr_history_100 then want["r.TSR.History.ScreenPercentage"] = 100 end
    -- Texture mip bias. Unreal uses log2(render fraction) + Offset, never below Min (defaults -0.3, -2).
    -- auto = NVIDIA's DLSS recommendation log2(render / output) - 1: Offset -1, and Min low enough
    -- that Ultra Performance (-2.6) isn't clamped.
    want["r.ViewTextureMipBias.Offset"] = cfg.mip_bias == "auto" and -1 or cfg.mip_bias
    want["r.ViewTextureMipBias.Min"] = cfg.mip_bias == "auto" and -3 or -2
    return want
end

local function overrides_apply(want)
    local ksl = StaticFindObject("/Script/Engine.Default__KismetSystemLibrary")
    local ok, set, restored = true, {}, {}
    for _, name in ipairs(OVERRIDES) do
        local value, target = want[name], nil
        if value ~= nil then
            if game_values[name] == nil then
                local okr, v = pcall(function() return ksl:GetConsoleVariableFloatValue(name) end)
                if okr and type(v) == "number" then game_values[name] = v end
            end
            target = value
        else
            target = game_values[name]
        end
        if target ~= nil then
            local text = string.format("%g", target)
            if not console(name .. " " .. text) then
                ok = false
            elseif value ~= nil then
                table.insert(set, name .. "=" .. text)
            else
                game_values[name] = nil
                table.insert(restored, name .. "=" .. text)
            end
        end
    end
    if #set > 0 then log("set: " .. table.concat(set, " ")) end
    if #restored > 0 then log("back to the game's own: " .. table.concat(restored, " ")) end
    return ok
end

-- Addresses only: a mesh object kept from an earlier frame may have been freed since, and touching
-- it (even to ask whether it's valid) can crash. Objects are only used in the frame they're found.
local changed_addr = {}     -- address -> true, the meshes we switched on (to undo)
local notify_registered = false

local function mesh_on(c)
    local ok, on = pcall(function() return c.bPerBoneMotionBlur end)
    if ok and on == false and pcall(function() c.bPerBoneMotionBlur = true end) then
        changed_addr[c:GetAddress()] = true
        return true
    end
    return false
end

-- One pass over every skinned mesh, all in this frame. Runs when face_motion is switched on and
-- after a map change; meshes created later are handled as they're created (below).
local function face_motion_full_pass()
    local t0 = os.clock()
    local comps = FindAllOf("SkinnedMeshComponent") or {}
    local total, switched = 0, 0
    for _, c in ipairs(comps) do
        if c and c:IsValid() then
            total = total + 1
            if mesh_on(c) then switched = switched + 1 end
        end
    end
    log(string.format("face_motion: %d skinned meshes, switched per-bone motion on for %d (%.0f ms)", total, switched, (os.clock() - t0) * 1000))
end

local function face_motion_notify()
    if notify_registered then return end
    notify_registered = true
    for _, cls in ipairs({ "/Script/Engine.SkinnedMeshComponent", "/Script/Engine.SkeletalMeshComponent" }) do
        local ok, err = pcall(NotifyOnNewObject, cls, function(c)
            if face_motion_on then pcall(mesh_on, c) end
        end)
        if not ok then log("face_motion: can't watch new " .. cls .. ": " .. tostring(err)) end
    end
end

local function face_motion_undo()
    local n = 0
    for _, c in ipairs(FindAllOf("SkinnedMeshComponent") or {}) do
        if c and c:IsValid() and changed_addr[c:GetAddress()] then
            pcall(function() c.bPerBoneMotionBlur = false end)
            n = n + 1
        end
    end
    changed_addr = {}
    log(string.format("face_motion off: restored %d meshes", n))
end

local function safe_get(obj, prop)
    local ok, v = pcall(function() return obj[prop] end)
    if ok then return v end
    return nil
end

local function player_pawn()
    local pc = player_controller()
    if not pc then return nil end
    local pawn = safe_get(pc, "Pawn")
    if pawn and pawn:IsValid() then return pawn end
    return nil
end

-- Tells the add-on that this script runs, and which version, for its log and menu. Once per launch.
local reported = false
local function report_running(ini_path)
    if reported then return end
    reported = true
    local f = io.open((ini_path:gsub("AincradDLSS%.ini$", "AincradDLSS.script.txt")), "w")
    if not f then log("can't write AincradDLSS.script.txt") return end
    f:write("version=" .. SCRIPT_VERSION .. "\n")
    f:close()
end

local function apply(force)
    local text, path = read_ini()
    if not text then
        if force then log("AincradDLSS.ini not found (looked next to the ReShade add-on)") end
        return
    end
    report_running(path)

    local pc = player_controller()
    local pc_changed = pc ~= nil and pc:IsValid() and pc:GetAddress() ~= last_pc
    if text == last_text and not pc_changed and not force then
        return
    end

    local cfg = parse(text)
    local ok = true
    -- At Anti-Aliasing Level 0 TSR doesn't run even when it's the chosen method. Set once per launch.
    -- The console outranks the game's settings menu, so the level stays at 3 until the game is restarted.
    if cfg.enabled and not aa_level_done then
        local ksl = StaticFindObject("/Script/Engine.Default__KismetSystemLibrary")
        local function level()
            local okr, v = pcall(function() return ksl:GetConsoleVariableIntValue("sg.AntiAliasingQuality") end)
            return okr and tostring(v) or "?"
        end
        local before = level()
        if console("sg.AntiAliasingQuality 3") then
            aa_level_done = true
            log("anti-aliasing level: " .. before .. " -> " .. level())
        end
    end
    -- DLSS or FSR replaces TSR, so TSR must stay the anti-aliasing method
    ok = console("r.AntiAliasingMethod 4") and ok
    -- After the anti-aliasing level: that sets the game's own TSR history value
    ok = overrides_apply(overrides_wanted(cfg)) and ok

    if cfg.face_motion then
        ok = console("r.Velocity.EnableVertexDeformation 1") and ok
        local was_on = face_motion_on
        face_motion_on = true
        face_motion_notify()
        if not was_on or pc_changed then
            local okp, errp = pcall(face_motion_full_pass)
            if not okp then log("face_motion error: " .. tostring(errp)) end
        end
    elseif face_motion_on then
        console("r.Velocity.EnableVertexDeformation 2")   -- engine default (auto)
        face_motion_on = false
        local oku, erru = pcall(face_motion_undo)
        if not oku then log("face_motion error: " .. tostring(erru)) end
    end

    mouse.want_off = cfg.mouse_smoothing_off
    -- Motion blur: the value we want for each console variable, nil = the game's own
    postfx.want = {
        ["r.MotionBlurQuality"] = cfg.motion_blur == "off" and 0 or nil,
        ["r.MotionBlur.Amount"] = cfg.motion_blur == "custom" and (cfg.motion_blur_amount / 100) or nil,
    }
    fulltick.want = cfg.character_full_tick

    if ok then
        last_text = text
        if pc and pc:IsValid() then last_pc = pc:GetAddress() end
        log(string.format("applied from %s: render_scale=%s tsr_history_100=%s",
            path, cfg.render_scale == 0 and "game" or tostring(cfg.render_scale), tostring(cfg.tsr_history_100))
            .. " face_motion=" .. tostring(cfg.face_motion) .. " character_full_tick=" .. tostring(cfg.character_full_tick)
            .. " mouse_smoothing_off=" .. tostring(cfg.mouse_smoothing_off)
            .. " motion_blur=" .. cfg.motion_blur .. (cfg.motion_blur == "custom" and ("(" .. cfg.motion_blur_amount .. "%)") or ""))
    end
end

-- ---- frame rate cap through the game (t.MaxFPS) -------------------------------------------------
-- The ReShade add-on writes AincradDLSS.runtime.txt (game_max_fps=N) when frame generation limits
-- the frame rate through the game's own cap. UE waits for that cap before it reads its clock, so
-- each frame's time step matches when it reaches the screen. Re-applied after a map change.
local maxfps = { applied = nil, pc = nil }

local function read_runtime()
    local _, path = read_ini()
    if not path then return 0 end
    local f = io.open((path:gsub("AincradDLSS%.ini$", "AincradDLSS.runtime.txt")), "r")
    if not f then return 0 end
    local text = f:read("*a")
    f:close()
    return tonumber(text:match("game_max_fps%s*=%s*([%d%.]+)")) or 0
end

local function read_maxfps()
    local ksl = StaticFindObject("/Script/Engine.Default__KismetSystemLibrary")
    if not ksl or not ksl:IsValid() then return nil end
    local ok, v = pcall(function() return ksl:GetConsoleVariableFloatValue("t.MaxFPS") end)
    if ok and type(v) == "number" then return v end
    return nil
end

local function maxfps_pass()
    local want = read_runtime()
    local pc = pc_obj and pc_obj:IsValid() and pc_obj:GetAddress() or nil
    if want == 0 and not maxfps.applied then return end       -- never touched it: leave the game's value
    if want == maxfps.applied and pc == maxfps.pc then
        -- The game sets t.MaxFPS itself at times (menus, loading, settings). Put ours back.
        local cur = read_maxfps()
        if cur == nil or want == 0 or math.abs(cur - want) < 0.05 then return end
        if console(string.format("t.MaxFPS %.2f", want)) then
            maxfps.resets = (maxfps.resets or 0) + 1
            if maxfps.resets <= 10 then
                log(string.format("frame cap: the game changed t.MaxFPS to %.2f, set back to %.2f", cur, want))
            end
        end
        return
    end
    if console(string.format("t.MaxFPS %.2f", want)) then
        if want ~= maxfps.applied then
            log((want > 0 and string.format("frame cap: t.MaxFPS %.2f", want) or "frame cap: t.MaxFPS 0 (off)")
                .. " (reads back as " .. tostring(read_maxfps()) .. ")")
        end
        maxfps.applied, maxfps.pc = want, pc
        if want == 0 then maxfps.applied = nil end
    end
end

-- ---- motion blur --------------------------------------------------------------------------------
-- Console variables, so they override the game's post-process settings. The game's own values are
-- remembered the first time one is changed and put back when the option is switched off. The game
-- may set them again (graphics settings, scalability): checked every 2 seconds and re-applied.
local POSTFX_VARS = { "r.MotionBlurQuality", "r.MotionBlur.Amount" }

local function read_cvar(name)
    local ksl = StaticFindObject("/Script/Engine.Default__KismetSystemLibrary")
    if not ksl or not ksl:IsValid() then return nil end
    local ok, v = pcall(function() return ksl:GetConsoleVariableFloatValue(name) end)
    if ok and type(v) == "number" then return v end
    return nil
end

local function fmt(v) return v == math.floor(v) and string.format("%d", v) or string.format("%.2f", v) end

local function postfx_pass()
    if not player_controller() then return end
    if not postfx.logged then
        postfx.logged = true
        local parts = {}
        for _, n in ipairs(POSTFX_VARS) do
            local v = read_cvar(n)
            table.insert(parts, n .. "=" .. (v and fmt(v) or "?"))
        end
        log("motion blur: the game's values " .. table.concat(parts, " "))
    end
    for _, n in ipairs(POSTFX_VARS) do
        local want = postfx.want[n]
        local cur = read_cvar(n)
        if want ~= nil then
            if cur == nil or math.abs(cur - want) > 0.001 then
                if postfx.saved[n] == nil and cur ~= nil then postfx.saved[n] = cur end
                if console(n .. " " .. fmt(want)) then
                    postfx.resets = postfx.resets + 1
                    if postfx.resets <= 20 then
                        log(string.format("motion blur: %s %s -> %s", n, cur and fmt(cur) or "?", fmt(want)))
                    end
                end
            end
        elseif postfx.saved[n] ~= nil then
            if console(n .. " " .. fmt(postfx.saved[n])) then
                log(string.format("motion blur: %s restored to the game's %s", n, fmt(postfx.saved[n])))
                postfx.saved[n] = nil
            end
        end
    end
end

-- ---- mouse smoothing ---------------------------------------------------------------------------
-- UE's old mouse smoothing (InputSettings.bEnableMouseSmoothing) averages mouse movement over an
-- assumed sample interval. With a high-rate mouse and a capped frame rate it turns smooth input into
-- uneven per-frame turns. Turned off by default (mouse_smoothing_off=0 in the ini keeps the game's).

local function mouse_pass()
    local is = StaticFindObject("/Script/Engine.Default__InputSettings")
    if not is or not is:IsValid() then return end
    local cur = safe_get(is, "bEnableMouseSmoothing")
    if mouse.want_off and cur == true then
        if mouse.saved == nil then mouse.saved = cur end
        if pcall(function() is.bEnableMouseSmoothing = false end) then log("mouse: smoothing turned off") end
    elseif not mouse.want_off and mouse.saved ~= nil then
        pcall(function() is.bEnableMouseSmoothing = mouse.saved end)
        log("mouse: smoothing restored")
        mouse.saved = nil
    end
end

-- ---- player character tick rate --------------------------------------------------------------
-- The game ticks the player character at most 60 times a second (tick interval 1/60), and mouse
-- look is applied in that tick. Above 60 FPS some frames get no camera turn and the next gets
-- two frames' worth: the camera judders while panning. Ticking it every frame fixes that.
local function fulltick_pass()
    local pawn = player_pawn()
    local addr = pawn and pawn:GetAddress() or nil
    -- Only the address is kept between checks (an old character object may have been freed): the
    -- saved interval is put back only on the same, current character.
    if fulltick.saved and (not fulltick.want or fulltick.pawn ~= addr) then
        if pawn and fulltick.pawn == addr then
            pcall(function() pawn:SetActorTickInterval(fulltick.saved) end)
            log(string.format("character_full_tick: tick interval restored to %.4f", fulltick.saved))
        end
        fulltick.saved, fulltick.pawn = nil, nil
    end
    if not fulltick.want or not pawn then return end
    local ok, interval = pcall(function() return pawn:GetActorTickInterval() end)
    if not ok or not interval or interval <= 0 then return end
    if pcall(function() pawn:SetActorTickInterval(0) end) then
        if not fulltick.saved then fulltick.saved, fulltick.pawn = interval, addr end
        log(string.format("character_full_tick: player character tick interval %.4f -> every frame", interval))
    end
end

-- Check every 2 seconds: picks up a new world / player controller and edits to the ini
local slow_logged = 0
local face_pawn = nil   -- address of the player character the last face_motion pass saw
LoopAsync(2000, function()
    ExecuteInGameThread(function()
        local t0 = os.clock()
        local ok, err = pcall(apply, false)
        if not ok then log("error: " .. tostring(err)) end
        -- A new player character means a new map has finished loading: switch its meshes over in one go
        local okp, pawn = pcall(player_pawn)
        local paddr = okp and pawn and pawn:GetAddress() or nil
        if paddr and paddr ~= face_pawn then
            face_pawn = paddr
            if face_motion_on then
                local okf, errf = pcall(face_motion_full_pass)
                if not okf then log("face_motion error: " .. tostring(errf)) end
            end
        end
        local ok7, err7 = pcall(fulltick_pass)
        if not ok7 then log("character_full_tick error: " .. tostring(err7)) end
        local okx, errx = pcall(postfx_pass)
        if not okx then log("motion blur error: " .. tostring(errx)) end
        local ok6, err6 = pcall(mouse_pass)
        if not ok6 then log("mouse error: " .. tostring(err6)) end
        local ok5, err5 = pcall(maxfps_pass)
        if not ok5 then log("frame cap error: " .. tostring(err5)) end
        local ms = (os.clock() - t0) * 1000
        if ms > 5 and slow_logged < 5 then
            log(string.format("settings check took %.1f ms on the game thread", ms))
            slow_logged = slow_logged + 1
        end
    end)
    return false
end)

log("loaded")
