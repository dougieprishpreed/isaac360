-- isaac360 targeted test (tools/stage_console.py --targeted-test): a new run on HARD plays itself for ~13 minutes on the
-- seed GXX8 62M6, each step on the screen and in the log ("isaac360 targeted test: ..."), the player unhurt:
--   1. a room's top wall lost after a Continue (console boots 47, 53, 54; not seen on the PC): Exits and Continues in
--      the Void's start room (4), Gehenna's boss room (4) and the Burning Basement's boss room (3), a picture 2 s after
--      each (shot_wall_<floor>_<n>.bmp, with the room's 1024x512 targets: _tex<name>.bmp) and the room as entered (_0);
--      isaac360_args.txt's ISAAC360_TRACE_LOADS keeps each Continue's load frame's passes and draws in the log;
--   2. Downpour's boss fought for 30 s with no pictures taken (the hitch at its projectile);
--   3. Hush for 70 s, its health stepped down to 60, 30 and 10% so its later phases come;
--   4. mass deaths: the Death card among twenty Gapers, Mama Mega!, a boss killed (Dross's: its gibs);
--   5. the heaviest rooms and bosses the PC sweeps found (each its own room line: game ms, GPU ms a frame);
--   6. Exit to the title screen, which it stays on (the menu's hitches); quit from there.
-- A new run on Hard starts it again. Appended to an overlay copy of the game's resources/scripts/main.lua in save/overlay.
local isaac360Targeted = RegisterMod("isaac360 targeted test", 1)
local T = {updates = -1, step = 0, label = "", waiting = false, waitedFrom = 0, exits = 0, seedTries = 0,
           needSeed = false, runs = 0, shotAt = -1, shotName = "", floor = "", hush = nil}
local SEED = "GXX8 62M6"

local function say(s)
    T.label = s
    Isaac.DebugString("isaac360 targeted test: " .. s)
end
local function player() return Isaac.GetPlayer(0) end
local function command(c) return function() Isaac.ExecuteCommand(c) end end
local function shot(name) return function() Isaac.DebugString("shot: " .. name) end end
local function start_room() Game():ChangeRoom(Game():GetLevel():GetStartingRoomIndex()) end
local function boss_room()
    local rooms = Game():GetLevel():GetRooms()
    for i = 0, rooms.Size - 1 do
        local d = rooms:Get(i)
        if d and d.Data and d.Data.Type == RoomType.ROOM_BOSS then Game():ChangeRoom(d.SafeGridIndex) return end
    end
end
local function kill_all()
    for _, e in ipairs(Isaac.GetRoomEntities()) do
        if e:IsActiveEnemy(false) and e:IsVulnerableEnemy() then e:Kill() end
    end
end
local function gapers()
    local room = Game():GetRoom()
    local centre = room:GetGridIndex(room:GetCenterPos())
    local width = room:GetGridWidth()
    for i = 1, 10 do
        for row = -1, 1, 2 do
            Isaac.Spawn(EntityType.ENTITY_GAPER, 0, 0, room:GetGridPosition(centre + (i - 5) * 2 + row * width),
                        Vector(0, 0), nil)
        end
    end
end
-- the room's bosses at a share of their health
local function boss_health(share)
    return function()
        for _, e in ipairs(Isaac.GetRoomEntities()) do
            if e:IsBoss() and e:IsVulnerableEnemy() then e.HitPoints = e.MaxHitPoints * share end
        end
    end
end
local function exit_and_continue()
    T.exits = T.exits + 1
    say(T.floor .. ": Exit to the menu and Continue (" .. T.exits .. ")")
    T.waiting, T.waitedFrom = true, 0
    Isaac.DebugString("isaac360 pad: N4 w40 H4 w30 E4 w300 E4")
end

local steps, at = {}, 0
local function step(dt, label, action)
    at = at + dt
    steps[#steps + 1] = {at, label, action}
end

-- 1. walls after Continues
local function wall_floor(stage, name, label, boss, cycles)
    step(30, label .. ": Exits and Continues (" .. cycles .. ")", function()
        T.floor = name
        T.exits = 0
        Isaac.ExecuteCommand("stage " .. stage)
    end)
    if boss then step(60, nil, boss_room) end
    step(90, nil, shot("wall_" .. name .. "_0"))
    for _ = 1, cycles do step(150, nil, exit_and_continue) end
    step(150, nil, nil)
end
wall_floor("12", "void", "the Void's start room", false, 4)
wall_floor("5d", "gehenna", "Gehenna's boss room", true, 4)
wall_floor("1b", "burning", "the Burning Basement's boss room", true, 3)

-- 2. Downpour's boss, no pictures
step(30, nil, function() T.floor = "downpour" Isaac.ExecuteCommand("stage 1c") end)
step(60, "Downpour's boss (30 s, no pictures)", boss_room)
step(900, nil, nil)

-- 3. Hush, its later phases
step(30, nil, function() T.floor = "blue womb" Isaac.ExecuteCommand("stage 9") end)
step(60, "Hush (70 s; its health at 60, 30 and 10% on the way)", boss_room)
step(450, "Hush at 60%", boss_health(0.6))
step(600, "Hush at 30%", boss_health(0.3))
step(600, "Hush at 10%", boss_health(0.1))
step(450, nil, nil)

-- 4. mass deaths
step(30, nil, command("stage 1"))
step(60, nil, command("goto d.420"))
step(20, "twenty Gapers, the Death card", gapers)
step(60, nil, function() player():UseCard(Card.CARD_DEATH) end)
step(240, "twenty Gapers, Mama Mega!", gapers)
step(60, nil, function() player():UseActiveItem(CollectibleType.COLLECTIBLE_MAMA_MEGA) end)
step(240, nil, start_room)
step(30, nil, function() T.floor = "dross" Isaac.ExecuteCommand("stage 1d") end)
step(60, "Dross's boss killed after 5 s (its gibs)", boss_room)
for _ = 1, 12 do step(15, nil, kill_all) end         -- again until it is dead (a boss in parts outlives one kill)
step(240, nil, start_room)

-- 5. the heaviest rooms and bosses a run can meet (PC sweeps of every room layout's enemy count and of every boss of
-- entities2.xml, ranked by the game code they run a frame): each room entered for 12 s, each boss spawned in the
-- Basement's empty room 420 for 12 s with its health at 60 then 25% (each its own room line in the log)
local HEAVY_ROOMS = {
    {"1c", "Downpour", 355}, {"5b", "Dank Depths", 417}, {"3b", "Flooded Caves", 463}, {"7b", "Scarred Womb", 410},
    {"3d", "Ashpit", 95}, {"3c", "Mines", 173}, {"7", "Womb", 391}, {"3b", "Flooded Caves", 741},
}
for _, r in ipairs(HEAVY_ROOMS) do
    step(30, nil, function() T.floor = r[2] Isaac.ExecuteCommand("stage " .. r[1]) end)
    step(60, r[2] .. ": room " .. r[3] .. ", one of the heaviest (12 s)", command("goto d." .. r[3]))
    step(360, nil, start_room)
end
local HEAVY_BOSSES = {
    {909, 0, "The Scourge"}, {79, 2, "The Blighted Ovum"}, {903, 0, "The Visage"}, {266, 0, "Mama Gurdy"},
    {912, 0, "Mother"}, {950, 0, "Dogma"}, {904, 0, "Siren"}, {406, 1, "Ultra Greedier"}, {412, 0, "Delirium"},
}
-- the floor change console boots 57 and 58 froze in, every time (boot 59, waiting for the GPU after each command in
-- the serial mode, did not): the flight recorder (gl_vk.cpp) keeps each GPU command, GPU memory taken and given back,
-- each submit and wait and the game's log lines, and its own thread writes them to isaac360_flight.log every 20 ms,
-- nothing waited for, through the floor's load
step(30, nil, function() Isaac.DebugString("isaac360 flight: on") end)
step(1, nil, command("stage 1"))
step(60, nil, function() Isaac.DebugString("isaac360 flight: off") end)   -- the floor's load and its first two seconds
for _, b in ipairs(HEAVY_BOSSES) do
    step(60, nil, command("goto d.420"))
    step(30, b[3] .. " spawned (12 s; 60% and 25% health on the way)", function()
        local room = Game():GetRoom()
        player().Position = room:GetCenterPos() + Vector(0, 120)
        for slot = 0, 7 do
            local d = room:GetDoor(slot)
            if d then d:Close(true) end
        end
        Isaac.Spawn(b[1], b[2], 0, room:GetCenterPos() + Vector(0, -60), Vector(0, 0), nil)
    end)
    step(120, nil, boss_health(0.6))
    step(120, nil, boss_health(0.25))
    step(120, nil, function()
        for _, e in ipairs(Isaac.GetRoomEntities()) do
            if e.Type ~= EntityType.ENTITY_PLAYER then e:Remove() end
        end
    end)
    step(10, nil, start_room)
end

-- 6. the title screen
step(60, "done: Exit to the title screen (stay on it a while, then quit)", function()
    T.waiting, T.waitedFrom, T.done = false, 0, true
    Isaac.DebugString("isaac360 pad: N4 w40 H4 w30 E4")
end)

local function reset()
    T.updates, T.step, T.label = -1, 0, ""
    T.waiting, T.waitedFrom, T.exits, T.shotAt, T.done = false, 0, 0, -1, false
end

isaac360Targeted:AddCallback(ModCallbacks.MC_POST_GAME_STARTED, function(_, continued)
    if continued then
        if T.waiting then
            T.waiting = false
            say(T.floor .. ": continued after Exit " .. T.exits)
            T.shotAt, T.shotName = T.updates + 60, "wall_" .. T.floor .. "_" .. T.exits
        end
        return
    end
    if T.updates >= 0 and Game().Difficulty ~= Difficulty.DIFFICULTY_HARD then
        say("a run on another difficulty: the test stops")
        reset()
        T.label = ""
        return
    end
    if Game().Difficulty ~= Difficulty.DIFFICULTY_HARD then return end
    if Game():GetSeeds():GetStartSeedString() ~= SEED and T.seedTries < 3 then
        reset()
        T.seedTries = T.seedTries + 1
        T.needSeed = true
        return
    end
    reset()
    T.seedTries = 0
    T.runs = T.runs + 1
    T.updates, T.step = 0, 1
    say("starting, run " .. T.runs .. " this session (about 13 minutes; the controller can be put down)")
end)

isaac360Targeted:AddCallback(ModCallbacks.MC_POST_UPDATE, function()
    if T.needSeed then
        T.needSeed = false
        Isaac.ExecuteCommand("seed " .. SEED)
        return
    end
    if T.updates < 0 then return end
    if T.waiting then
        T.waitedFrom = T.waitedFrom + 1
        if T.waitedFrom < 600 then return end
        T.waiting = false
        say("Exit " .. T.exits .. " did not happen: going on")
    end
    T.updates = T.updates + 1
    if T.shotAt >= 0 and T.updates >= T.shotAt then
        T.shotAt = -1
        Isaac.DebugString("shot: " .. T.shotName)
    end
    while T.step <= #steps and steps[T.step][1] <= T.updates do
        local s = steps[T.step]
        T.step = T.step + 1
        if s[2] then say(s[2]) end
        if s[3] then
            local ok, err = pcall(s[3])
            if not ok then say("error: " .. tostring(err)) end
        end
        if T.waiting then break end
    end
end)

isaac360Targeted:AddCallback(ModCallbacks.MC_ENTITY_TAKE_DMG, function(_, e)
    if T.updates >= 0 and e.Type == EntityType.ENTITY_PLAYER then return false end
end)

isaac360Targeted:AddCallback(ModCallbacks.MC_POST_RENDER, function()
    if T.updates >= 0 and T.label ~= "" then
        Isaac.RenderText("isaac360 targeted test: " .. T.label, 60, 220, 1, 1, 1, 1)
    end
end)
