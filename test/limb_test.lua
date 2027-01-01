-- Exercise the companion's real limb timer with a synthetic clock and fresh actors.
local path = "ue4ss/AincradDLSS/Scripts/main.lua"
assert(loadfile(path))
local file = assert(io.open(path))
local src = file:read("*a")
file:close()
local start = assert(src:find("local limb = ", 1, true))
local stop = assert(src:find("local limb_timer =", start, true))
local list, meshes, now, map, scans, cost = {}, {}, 0, 1, 0, 0.004
local env = setmetatable({
    os = {clock = function() return now end},
    log = function() end,
    actor_list = list,
    characters = function() return list end,
    actors_clear = function() end,
    townsperson = function(i) now = now + cost return list[i] end,
    player_pawn = function() return {GetAddress = function() return map end} end,
    FindAllOf = function() scans = scans + 1 return meshes end
}, {__index = _G})
local limb, tick = assert(load(src:sub(start, stop - 1) .. "\nreturn limb, limb_tick", "limb", "t", env))()
local function actor(index, parts)
    local mesh = {AttachChildren = {}, bPerBoneMotionBlur = false,
        IsValid = function() return true end, IsVisible = function() return false end,
        GetAddress = function(self) return self.id end}
    mesh.id = #meshes + 1
    table.insert(meshes, mesh)
    for i = 2, parts do
        local part = setmetatable({id = #meshes + 1, AttachChildren = {}, bPerBoneMotionBlur = false}, {__index = mesh})
        table.insert(meshes, part)
        table.insert(mesh.AttachChildren, part)
    end
    list[index] = {Mesh = mesh}
end
limb.checked, limb.want = true, true
for i = 1, 12 do actor(i, 2) end
tick()
assert(limb.total == 2 and limb.resume == 6)
local old = list[6].Mesh
actor(6, 2)
tick()
assert(not old.bPerBoneMotionBlur and list[6].Mesh.bPerBoneMotionBlur)
for i = 1, 10 do tick() end
assert(limb.total == 24 and not limb.resume)
limb.want = false
tick()
for _, m in ipairs(meshes) do assert(not m.bPerBoneMotionBlur) end
assert(scans == 1)
cost, limb.want = 0, true
actor(2, 47)
tick()
assert(limb.total == 49 and limb.resume == 10, "finish the current character")
map = 2
for i = 12, 2, -1 do list[i] = nil end
tick()
assert(not limb.resume and limb.total == 0)
limb.want = false
tick()
assert(scans == 1, "no global scan for an empty undo")
print("PASS: limb time and mesh budgets, replacement, map change, undo")
