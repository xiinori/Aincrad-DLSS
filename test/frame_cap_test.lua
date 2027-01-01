-- Test the real UE4SS cap handler without loading UE4SS/the game.
-- Run from the repository root: lua test/frame_cap_test.lua (or texlua).
local f = assert(io.open("ue4ss/AincradDLSS/Scripts/main.lua", "r"))
local source = f:read("*a"); f:close()
local first = assert(source:find("local maxfps = ", 1, true))
local last = assert(source:find("-- ---- motion blur", first, true))
local game_fps, runtime, writes = 60, nil, 0
local pc = { IsValid = function() return true end, GetAddress = function() return 123 end }
local ksl = { IsValid = function() return true end, GetConsoleVariableFloatValue = function(_, name)
    assert(name == "t.MaxFPS"); return game_fps
end }
local env = setmetatable({
    read_ini = function() return "", "AincradDLSS.ini" end,
    pc_obj = pc,
    StaticFindObject = function() return ksl end,
    log = function() end,
    console = function(cmd)
        game_fps = assert(tonumber(cmd:match("^t.MaxFPS (.+)$")))
        writes = writes + 1
        return true
    end,
    io = { open = function()
        if runtime == nil then return nil end
        return { read = function() return runtime end, close = function() end }
    end },
}, { __index = _G })
local pass = assert(load(source:sub(first, last - 1) .. "\nreturn maxfps_pass", "frame cap", "t", env))()
local function set(value) runtime = value and ("game_max_fps=" .. value .. "\n") or nil; pass() end
set(nil); assert(game_fps == 60 and writes == 0, "no cap leaves game alone")
set(80); assert(game_fps == 80)
set(40); assert(game_fps == 40)
runtime = ""; pass(); assert(game_fps == 40, "malformed file is not Off")
game_fps = 30; pass(); assert(game_fps == 30)
set(40); assert(game_fps == 40, "game changed the cap; put it back")
set(0); assert(game_fps == 60, "restore original cap")
set(0); assert(game_fps == 60 and writes == 4, "don't write after restoring")
game_fps = 120; set(50); set(0); assert(game_fps == 120, "new cycle remembers new cap")
print("PASS: frame cap apply, reapply, restore, malformed file, second cycle")
