-- Aincrad DLSS companion: applies the render scale as r.ScreenPercentage.
-- The game's Engine.ini can't be written, so the render scale is set through the console instead.
-- Reads render_scale, tsr_history_100, face_motion, character_full_tick and mouse_smoothing_off from
-- AincradDLSS.ini next to the ReShade add-on, and applies the frame cap the add-on asks for (t.MaxFPS).
-- face_motion (experimental): turns on per-bone motion vectors for every skinned mesh, so animated
-- characters (faces included, when they're bone-driven) write proper motion data for DLSS/TSR.

local SCRIPT_VERSION = "0.22.4"   -- same as ADLSS_VERSION_NUMBER in the add-on (src/common.hpp)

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

-- Runs f again and again on the game thread, with ms between the runs.
-- Not with LoopAsync where it can be helped: that runs on UE4SS's own thread and hands f over each time, while the
-- game thread may be using the same Lua state. In a test build that most likely broke UE4SS's list of functions, and UE4SS
-- then stopped running the scripts of all mods. LoopInGameThreadWithDelay takes f once and stays on the game thread.
-- With newer_only it does nothing on a UE4SS without that function, and returns false.
local lists_safe = false   -- functions that fill a table with a list only work safely when our timers run this way
local function every(ms, f, newer_only)
    if type(LoopInGameThreadWithDelay) == "function" then
        local ok, err = pcall(LoopInGameThreadWithDelay, ms, f)
        if ok then
            lists_safe = true
            return true
        end
        log("can't use LoopInGameThreadWithDelay: " .. tostring(err))
    end
    if newer_only then return false end
    LoopAsync(ms, function()
        ExecuteInGameThread(f)
        return false
    end)
    return true
end
local alive_logged = os.clock()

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
    local cfg = { render_scale = 0, tsr_history_100 = true, enabled = true, face_motion = false, crowd_detail = false, crowd_distance = 80, limb_motion = false, mouse_smoothing_off = true, character_full_tick = true, mip_bias = "auto",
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
            elseif key == "crowd_detail" then
                cfg.crowd_detail = (tonumber(value) or 0) ~= 0
            elseif key == "crowd_distance" then
                cfg.crowd_distance = math.floor(math.max(40, math.min(120, tonumber(value) or 80)))
            elseif key == "limb_motion" then
                cfg.limb_motion = (tonumber(value) or 0) ~= 0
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
    "r.Velocity.EnableVertexDeformation", "rod.me.RepresentationQuality",
}
local game_values = {}    -- name -> the game's own value, for the ones we have changed

-- Distant crowds, see further down. ready = the add-on has put our longer distance into quality set `slot`
local crowd = { detail = false, distance = 0, ready = false, slot = 2, wait = 0, id = 0, asked = nil, tries = 0, misses = 0, changed = false, refused = 0 }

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
    -- Material animation writes motion vectors (Unreal's own default is 2, auto)
    if cfg.face_motion then want["r.Velocity.EnableVertexDeformation"] = 1 end
    -- The game's crowd quality: 0 ultra, 1 high (its default), 2 medium, 3 low
    if cfg.crowd_detail then want["rod.me.RepresentationQuality"] = crowd.ready and crowd.slot or 0 end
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

-- ---- distant crowds -----------------------------------------------------------------------
-- The game's crowd system draws town characters as full characters nearby and as static mesh parts further
-- away, and those smear. Its crowd quality picks one of four sets of swap distances: 30 m on High, 40 m on
-- Ultra. For more, the add-on writes a longer distance into a set that isn't in use (AincradDLSS.crowd.txt,
-- diag_crowd_on_present in the add-on), and once it says that's done we switch the quality to that set.
-- The game only reads a set when the quality changes, so every change goes through Ultra first.
local function crowd_file(name)
    local _, path = read_ini()
    return path and (path:gsub("AincradDLSS%.ini$", name))
end

local function crowd_address(what, name)
    local ok, a = pcall(function()
        local o = StaticFindObject(name)
        return o and o:IsValid() and o:GetAddress() or nil
    end)
    if not ok or not a then log("crowd: " .. what .. " not found") return nil end
    return a
end

-- Unreal's own list of characters, which is much quicker than searching all objects.
-- It's asked for by a class of the engine itself, never by the townspeople's own: looking up something that isn't loaded
-- makes UE4SS go through every object, and the townspeople's class isn't loaded in the open world.
-- One table for every call: UE4SS 3.0.1 never lets go of a table it was given for a list, nor of the engine's copy
-- of that list (about 2 KB a call), which is also why the calls are spaced out once there's nothing to do.
local actor_list = {}
local function actors_clear()
    for i = #actor_list, 1, -1 do actor_list[i] = nil end
end
local function characters(pawn)
    actors_clear()   -- also needed before the call: what is in it is passed in
    local statics = StaticFindObject("/Script/Engine.Default__GameplayStatics")
    local class = StaticFindObject("/Script/Engine.Pawn")
    if statics and statics:IsValid() and class and class:IsValid() then statics:GetAllActorsOfClass(pawn, class, actor_list) end
    return actor_list
end

-- The townsperson at place i of that list, or nil if it's someone else or not in use. known = one table per pass.
local function townsperson(i, known)
    local a = actor_list[i]
    local ok, inner = pcall(function() return a:get() end)
    if ok and inner then a = inner end
    if not a:IsValid() or a.bHidden then return nil end
    local class = a:GetClass()
    local id = class:GetAddress()
    if known[id] == nil then known[id] = class:GetFName():ToString():find("MassNPC") ~= nil end
    return known[id] and a or nil
end

local function crowd_around()
    if not lists_safe then return false end
    local known, found = {}, false
    for i = 1, #characters(player_pawn()) do
        local ok, a = pcall(townsperson, i, known)
        if ok and a then found = true break end
    end
    actors_clear()
    return found
end

local function crowd_withdraw()
    if not crowd.asked then return end
    crowd.asked = nil
    os.remove(crowd_file("AincradDLSS.crowd.txt"))
end

-- metres = 0 asks for the game's own values back
local function crowd_ask(metres)
    local started = os.clock()
    local trait = nil
    for _, t in ipairs(FindAllOf("RODME_NPCVisualizationTrait") or {}) do
        if t and t:IsValid() then trait = trait or t:GetAddress() end
    end
    local lines = {}
    for _, m in ipairs(FindAllOf("MassEntitySubsystem") or {}) do
        if m and m:IsValid() then table.insert(lines, string.format("subsystem=%x\n", m:GetAddress())) end
    end
    local elapsed = (os.clock() - started) * 1000
    if elapsed > 5 then log(string.format("crowd: object search for %d m took %.1f ms", metres, elapsed)) end
    if not trait or #lines == 0 then return false end   -- no crowd here (main menu, or still loading)
    table.insert(lines, string.format("trait=%x\n", trait))
    local struct = crowd_address("the shared settings type", "/Script/RODMassEntity.RODME_VisualizationLODSharedFragment")
    if struct then table.insert(lines, string.format("struct=%x\n", struct)) end
    crowd.id = crowd.id + 1
    -- The limit on simpler characters at once has to grow too (25 at 40 m), or the game pulls the distance back in
    table.insert(lines, string.format("id=%d\nslot=%d\ndistance=%d\ncount=%d\nend\n", crowd.id, crowd.slot, metres * 100,
        math.floor(metres * 5 / 4)))
    os.remove(crowd_file("AincradDLSS.crowd_ok.txt"))
    local f = io.open(crowd_file("AincradDLSS.crowd.txt"), "w")
    if not f then log("can't write AincradDLSS.crowd.txt") return false end
    f:write(table.concat(lines))
    f:close()
    crowd.asked, crowd.tries = metres, 0
    return true
end

-- Called before the settings are applied
local function crowd_update(cfg)
    local detail = cfg.enabled and cfg.crowd_detail
    local distance = detail and cfg.crowd_distance or 0
    if detail == crowd.detail and distance == crowd.distance then return end
    log("crowd: crowd_detail=" .. tostring(detail) .. " crowd_distance=" .. distance)
    crowd_withdraw()
    crowd.detail, crowd.distance, crowd.ready, crowd.wait, crowd.misses, crowd.refused = detail, distance, false, 2, 0, 0
    -- Never change the set the player's own quality setting uses
    local own = game_values["rod.me.RepresentationQuality"]
    if not own then
        local ksl = StaticFindObject("/Script/Engine.Default__KismetSystemLibrary")
        own = ksl:GetConsoleVariableIntValue("rod.me.RepresentationQuality")
    end
    if not crowd.changed then crowd.slot = own == 2 and 3 or 2 end
end

-- A new map has a new crowd, with the game's own distances
local function crowd_new_map()
    crowd_withdraw()
    crowd.changed = false
    if not crowd.detail then return end
    if crowd.ready then console("rod.me.RepresentationQuality 0") end
    crowd.ready, crowd.wait, crowd.misses, crowd.refused = false, 3, 0, 0
end

-- From the 2-second check
local function crowd_tick()
    if crowd.asked and not player_pawn() then
        -- A load has started, and the addresses in the request are about to be freed
        crowd_withdraw()
        crowd.wait = 3
        return
    end
    if crowd.asked then
        local f = io.open(crowd_file("AincradDLSS.crowd_ok.txt"), "r")
        local id = f and f:read("*a"):match("id=(%d+)")
        if f then f:close() end
        if tonumber(id) == crowd.id then
            os.remove(crowd_file("AincradDLSS.crowd_ok.txt"))
            crowd.changed = crowd.asked > 0
            crowd.asked = nil
            if crowd.changed and crowd.detail then
                crowd.ready = console("rod.me.RepresentationQuality " .. crowd.slot)
                log("crowd: " .. (crowd.ready and "switched to the longer distance" or "couldn't switch to the longer distance"))
            end
        else
            crowd.tries = crowd.tries + 1
            if crowd.tries >= 10 then
                if crowd.refused == 0 then log("crowd: the add-on couldn't change the distance (see AincradDLSS.log), staying on the game's own") end
                crowd_withdraw()
                -- Perhaps the crowd isn't there yet, so a few more tries, a minute apart
                crowd.refused = crowd.refused + 1
                if crowd.refused <= 5 then crowd.wait = 30 end
            end
        end
        return
    end
    if crowd.wait == 0 then return end
    crowd.wait = crowd.wait - 1
    if crowd.wait > 0 then return end
    if crowd.detail and crowd.distance > 40 then
        -- The crowd can turn up a while after the player does. Asking searches all objects, which can take long enough
        -- to feel, so only when there are townspeople. Where that can't be told, it stops after a few tries.
        if not player_pawn() then
            crowd.wait = 3   -- loading
        elseif lists_safe and not crowd_around() then
            crowd.wait = 2
        elseif not crowd_ask(crowd.distance) then
            crowd.misses = crowd.misses + 1
            crowd.wait = crowd.misses <= 3 and 5 or lists_safe and 30 or 0
        end
    else
        if crowd.changed then crowd_ask(0) end
    end
end

-- ---- limb motion for the crowd's simpler characters -------------------------------------------------
-- From 20 m on (or past the 15 detailed ones) the game turns per-bone motion off for a town character's body,
-- hair and hat, each time it sets one up. The upscaler then sees the character move, but not its arms and legs.
-- This turns it back on. Unreal reads the setting when it builds the mesh's render data, and hiding and showing
-- the mesh within one frame has it built anew.
-- The characters come from Unreal's own list, a quarter of them at a time. Searching all objects for the meshes takes
-- 25 ms or more, so that's done only once, when the first townspeople turn up, to check that a character's parts can
-- all be reached from its main mesh, as what is attached to it.
local limb = { want = false, on = false, checked = false, phase = 0, wait = 0, idle = 0, nobody = 0, tries = 0, slow = false, changed = {},
    total = 0, again = 0, faces = 0, passes = 0, sum = 0, worst = 0, logs = 0 }
local LIMB_BATCH = 48      -- target meshes per pass, rounded up to a whole character
local LIMB_LOG_EVERY = 240 -- passes

local function limb_meshes()
    local list = FindAllOf("RODME_SkeletalMeshComponent")
    if list and #list > 0 then return list end
    return FindAllOf("SkeletalMeshComponent") or {}
end

local function limb_refresh(c)
    if c:IsVisible() then
        c:SetVisibility(false, false)
        c:SetVisibility(true, false)
    end
end

local function limb_fix(c)
    local a = c:GetAddress()
    c.bPerBoneMotionBlur = true
    limb_refresh(c)
    if limb.changed[a] then limb.again = limb.again + 1 end
    limb.changed[a] = true
    limb.total = limb.total + 1
end

-- A character's meshes: the main one and everything attached to it. Only for use right away.
local function limb_parts(actor)
    local parts = {}
    local function add(c, depth)
        if not c or not c:IsValid() then return end
        if type(c.bPerBoneMotionBlur) == "boolean" then table.insert(parts, c) end
        if depth >= 3 then return end
        local children = c.AttachChildren
        for i = 1, #children do add(children[i], depth + 1) end
    end
    add(actor.Mesh, 0)
    return parts
end

-- The slow search. Returns whether limb_parts finds all parts of the characters.
local function limb_check()
    local t0 = os.clock()
    local seen, count, all, reached, missing = {}, 0, 0, 0, {}
    for _, c in ipairs(limb_meshes()) do
        if c and c:IsValid() then
            pcall(function()
                local o = c:GetOwner()
                if not o or not o:IsValid() then return end
                local a = o:GetAddress()
                if seen[a] == nil then
                    seen[a] = false
                    if not o.bHidden and o:GetClass():GetFName():ToString():find("MassNPC") then
                        count = count + 1
                        local found = {}
                        seen[a] = found
                        for _, part in ipairs(limb_parts(o)) do found[part:GetAddress()] = true end
                    end
                end
                if not seen[a] then return end
                all = all + 1
                if seen[a][c:GetAddress()] then
                    reached = reached + 1
                else
                    missing[c:GetFName():ToString()] = true
                end
            end)
        end
    end
    local names = {}
    for name in pairs(missing) do table.insert(names, name) end
    log(string.format("limb_motion: %d characters, %d of their %d parts found through the main mesh%s (%.0f ms)", count,
        reached, all, #names > 0 and ", not " .. table.concat(names, " ") or "", (os.clock() - t0) * 1000))
    return all > 0 and reached == all
end

-- Only used when the attached parts can't be used: everything in one go, every 5 seconds
local function limb_slow_pass()
    local t0, n = os.clock(), 0
    for _, c in ipairs(limb_meshes()) do
        if n >= 4 * LIMB_BATCH then break end
        if c and c:IsValid() then
            pcall(function()
                if c.bPerBoneMotionBlur then return end
                local o = c:GetOwner()
                if not o or not o:IsValid() or o.bHidden or not o:GetClass():GetFName():ToString():find("MassNPC") then return end
                limb_fix(c)
                n = n + 1
            end)
        end
    end
    if n > 0 and limb.logs < 30 then
        limb.logs = limb.logs + 1
        log(string.format("limb_motion: slow pass, turned on for %d (so far %d, %d of them again; %.0f ms)", n, limb.total, limb.again, (os.clock() - t0) * 1000))
    end
end
-- Finish the current character before yielding. Keep only numeric positions between
-- callbacks because Unreal may destroy any of the objects meanwhile.
local LIMB_SECONDS = 0.003
local function limb_fast_pass(pawn)
    if not pawn then return end
    local t0 = os.clock()
    if not limb.resume then
        limb.phase = (limb.phase + 1) % 4
        limb.idle, limb.nobody = limb.idle + 1, limb.nobody + 1
    end
    local left, known, check = LIMB_BATCH, {}, false
    local stride = limb.stride or (limb.nobody > 4 and 1 or 4)
    local first = limb.resume or (stride == 1 and 1 or 1 + limb.phase)
    limb.resume, limb.stride = nil, nil
    local count = #characters(pawn)
    for i = first, count, stride do
        if left <= 0 or (i > first and os.clock() - t0 >= LIMB_SECONDS) then
            limb.resume, limb.stride = i, stride
            limb.yields = (limb.yields or 0) + 1
            break
        end
        pcall(function()
            local a = townsperson(i, known)
            if not a then return end
            limb.nobody = 0
            if not limb.checked then check = true return end
            local before = left
            local parts = limb_parts(a)
            for _, c in ipairs(parts) do
                if c.bPerBoneMotionBlur == false then
                    limb_fix(c)
                    left = left - 1
                    limb.idle = 0
                end
            end
            if left == before then return end
            -- The game has just set this character up. Its face parts have the setting on already, but their render
            -- data may have been built before that (a guess), so they're built anew as well.
            for _, c in ipairs(parts) do
                if c.bPerBoneMotionBlur == true and not limb.changed[c:GetAddress()] then
                    limb_refresh(c)
                    limb.faces = limb.faces + 1
                end
            end
        end)
        if check then break end
    end
    local listed = #actor_list
    actors_clear()
    local ms = (os.clock() - t0) * 1000
    limb.passes, limb.sum, limb.worst = limb.passes + 1, limb.sum + ms, math.max(limb.worst, ms)
    if limb.passes >= LIMB_LOG_EVERY then
        if limb.logs < 10 then
            limb.logs = limb.logs + 1
            log(string.format("limb_motion: %d characters in the list%s, turned on for %d meshes so far (%d of them again), %d face parts refreshed; a pass took %.1f ms on average, %.1f at most, %d passes deferred work",
                listed, limb.nobody >= 4 and " but no townspeople" or "", limb.total, limb.again, limb.faces, limb.sum / limb.passes, limb.worst, limb.yields or 0))
        end
        limb.passes, limb.sum, limb.worst, limb.yields = 0, 0, 0, 0
    end
    if limb.resume then return end
    if check then
        if limb_check() then
            limb.checked = true
        elseif limb.tries < 2 then
            limb.tries = limb.tries + 1   -- maybe one was only half set up: look again in 3 seconds
            limb.wait = 12
        else
            log("limb_motion: some parts can't be reached that way, searching for them instead")
            limb.slow = true
        end
    elseif limb.nobody >= 4 then
        -- No townspeople around: look once a second, or less often if even that takes long enough to feel
        limb.wait = ms > 2 and 40 or 3
    elseif limb.idle >= 4 then
        limb.wait = 1   -- everyone looked at, nothing to do: half as often
    end
end

-- For a new map, or once it's off
local function limb_forget()
    limb.resume, limb.stride, limb.yields = nil, nil, 0
    limb.changed, limb.slow, limb.wait, limb.idle, limb.nobody, limb.tries = {}, false, 0, 0, 0, 0
    limb.total, limb.again, limb.faces, limb.passes, limb.sum, limb.worst, limb.logs = 0, 0, 0, 0, 0, 0, 0
end

local function limb_undo()
    if not next(limb.changed) then limb_forget() return end
    local started, n = os.clock(), 0
    for _, c in ipairs(limb_meshes()) do
        if c and c:IsValid() and limb.changed[c:GetAddress()] then
            pcall(function()
                c.bPerBoneMotionBlur = false
                limb_refresh(c)
                n = n + 1
            end)
        end
    end
    log(string.format("limb_motion off: restored %d meshes (%.1f ms)", n, (os.clock() - started) * 1000))
    limb_forget()
end

-- Up to four times a second
local function limb_tick()
    if not limb.want then
        limb.on = false
        limb_undo()
        return
    end
    limb.on = true
    local pawn = player_pawn()
    local addr = pawn and pawn:GetAddress()
    if addr and addr ~= limb.pawn then   -- a new map
        limb.pawn = addr
        limb_forget()
    end
    if limb.wait > 0 then
        limb.wait = limb.wait - 1
        return
    end
    if limb.slow then
        limb.wait = 20
        limb_slow_pass()
    else
        limb_fast_pass(pawn)
    end
end

local limb_timer = every(250, function()
    if not limb.want and not limb.on then return end
    local ok, err = pcall(limb_tick)
    if not ok then
        log("limb_motion error: " .. tostring(err))
        limb.wait = 40
    end
end, true)
if not limb_timer then log("limb_motion isn't available: it needs a newer UE4SS (with LoopInGameThreadWithDelay)") end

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
    crowd_update(cfg)
    -- After the anti-aliasing level: that sets the game's own TSR history value
    ok = overrides_apply(overrides_wanted(cfg)) and ok

    if cfg.face_motion then
        local was_on = face_motion_on
        face_motion_on = true
        face_motion_notify()
        if not was_on or pc_changed then
            local okp, errp = pcall(face_motion_full_pass)
            if not okp then log("face_motion error: " .. tostring(errp)) end
        end
    elseif face_motion_on then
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
    limb.want = cfg.enabled and cfg.limb_motion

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
local maxfps = { applied = nil, pc = nil, saved = nil }

local function read_runtime()
    local _, path = read_ini()
    if not path then return 0 end
    local f = io.open((path:gsub("AincradDLSS%.ini$", "AincradDLSS.runtime.txt")), "r")
    if not f then return 0 end
    local text = f:read("*a")
    f:close()
    -- A malformed file is not a request to turn the limit off.
    return tonumber(text:match("game_max_fps%s*=%s*([%d%.]+)"))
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
    if want == nil then return end
    local pc = pc_obj and pc_obj:IsValid() and pc_obj:GetAddress() or nil
    if want == 0 and not maxfps.applied then return end       -- never touched it: leave the game's value
    if want > 0 and maxfps.saved == nil then
        maxfps.saved = read_maxfps()
        if maxfps.saved == nil then return end                -- don't override what we can't restore
    end
    if want == 0 and maxfps.applied then
        if maxfps.saved ~= nil and console(string.format("t.MaxFPS %.2f", maxfps.saved)) then
            log(string.format("frame cap: restored the game's t.MaxFPS %.2f", maxfps.saved))
            maxfps.applied, maxfps.pc, maxfps.saved = nil, nil, nil
        end
        return
    end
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
            log(string.format("frame cap: t.MaxFPS %.2f", want)
                .. " (reads back as " .. tostring(read_maxfps()) .. ")")
        end
        maxfps.applied, maxfps.pc = want, pc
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
every(2000, function()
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
        local okd, errd = pcall(crowd_new_map)
        if not okd then log("crowd error: " .. tostring(errd)) end
    end
    local okc, errc = pcall(crowd_tick)
    if not okc then log("crowd error: " .. tostring(errc)) end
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
    -- Shows in the log that the script hasn't been stopped by an error
    if os.clock() - alive_logged >= 300 then
        alive_logged = os.clock()
        log("still running")
    end
end)

log("loaded 0.22.4 test 2 (Lua)")
