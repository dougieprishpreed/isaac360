-- isaac360 stress test (tools/stage_console.py --stress-test): a new run on HARD plays itself for ~15 minutes, so the
-- console can be left alone with it, its step on the screen and in the log ("isaac360 stress test: ..."). The run is
-- restarted on one seed, GXX8 62M6 (console boot 46's: its Downpour and Dross rooms and the Hush fight were the slow
-- ones), so every run of the test meets the same floors, rooms and bosses and their numbers compare run to run:
--   1. the known slow rooms: Downpour's 661 and Dross's 813 (water: every sprite drawn twice for the reflections, and
--      ~100 ambient effects), their bosses (Wormwood, Beelzeblub) fought and killed (the death's gibs), Hush's fight in
--      the Blue Womb; then busy rooms as a run meets them: camo champions (drawn camouflaged), fireplaces and an effect
--      (Retro Vision's pixelation, the Death card's smoke, the Tower card's explosions, a pill) in Downpour's 661,
--      Dross's 813, the Flooded Caves' and the Burning Basement's largest rooms; then the Necronomicon killing twenty
--      Gapers at once and Mama Mega! (gibs, explosions);
--   2. every floor and alternate floor from the Basement to the Void: each floor's largest room for 8 s, then its boss
--      room for 10 s, with an Exit and Continue in every third boss fight;
--   3. three Exits and Continues in a row;
--   4. Womb II: Mom's Heart's room, the heart killed after a few seconds; then the player walks into the big chest it
--      leaves, for the ending's video, the credits and the way back to the menu (no damage until the run ends).
-- Each room it visits is saved as a picture a few seconds in (shot_<floor>_<room>.bmp beside the XEX, written on a
-- thread of its own), the room each Continue returns to 2 s in (shot_continue_<n>.bmp), and the ending's video 3 s in
-- (shot_video.bmp), to compare the console's picture run to run. A new run on Hard after the test (or in the middle of
-- it) starts the test again from the beginning, so it can be run twice in one session.
-- The Exits go through the pad: the script prints the presses ("isaac360 pad: ...", shims_input.cpp: pause, down to
-- Exit Game, A, then A on the main menu's Continue), since the game's Lua runs only in a run. The game's own log and the
-- runtime's memory lines show what each step cost. The player takes no damage until the end. Other difficulties are
-- left alone. Appended to an overlay copy of the game's resources/scripts/main.lua in save/overlay.
local isaac360Stress = RegisterMod("isaac360 stress test", 1)
local stress = {updates = -1, step = 0, label = "", waiting = false, waitedFrom = 0, exits = 0, killing = 0,
                killed = false, seedTries = 0, needSeed = false, runs = 0, shotAt = -1, shotName = ""}

-- the test's state before a run starts it (again)
local function reset()
    stress.updates, stress.step, stress.label = -1, 0, ""
    stress.waiting, stress.waitedFrom, stress.exits = false, 0, 0
    stress.killing, stress.killed, stress.shotAt = 0, false, -1
end
local SEED = "GXX8 62M6"

local function say(s)
    stress.label = s
    Isaac.DebugString("isaac360 stress test: " .. s)
end

local function player() return Isaac.GetPlayer(0) end
local function command(c) return function() Isaac.ExecuteCommand(c) end end
local function shot(name) return function() Isaac.DebugString("shot: " .. name) end end
local function place(s) return (s or ""):lower():gsub("[^%w]+", "_") end
local function start_room() Game():ChangeRoom(Game():GetLevel():GetStartingRoomIndex()) end

-- the Basement's room 420 has no enemies of its own: twenty Gapers in two rows across its middle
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

-- enemies a floor has, camo champions among them, and fireplaces, in a ring around the room's centre; the player in
-- the middle and the doors shut, as in a fight (a goto room has none, and its open doors let the crowd push the
-- player out: the first PC run left the Burning Basement's room 4 s in)
local function busy(kind, count, camo, fires)
    return function()
        local room = Game():GetRoom()
        local c = room:GetCenterPos()
        player().Position = c
        for slot = 0, 7 do
            local door = room:GetDoor(slot)
            if door then door:Close(true) end
        end
        for i = 1, count do
            local a = i * 2 * math.pi / count
            local e = Isaac.Spawn(kind, 0, 0, room:FindFreePickupSpawnPosition(c + Vector(math.cos(a) * 160,
                                  math.sin(a) * 100), 0, true), Vector(0, 0), nil)
            local npc = e and e:ToNPC()
            if npc and i <= camo then npc:MakeChampion(npc.InitSeed, ChampionColor.CAMO, true) end
        end
        for i = 1, fires do
            local a = (i + 0.5) * 2 * math.pi / fires
            Isaac.Spawn(EntityType.ENTITY_FIREPLACE, i % 2 == 0 and 2 or 0, 0, room:FindFreePickupSpawnPosition(
                        c + Vector(math.cos(a) * 220, math.sin(a) * 130), 0, true), Vector(0, 0), nil)
        end
    end
end

-- every enemy in the room killed (a boss's death: its gibs)
local function kill_all()
    for _, e in ipairs(Isaac.GetRoomEntities()) do
        if e:IsActiveEnemy(false) and e:IsVulnerableEnemy() then e:Kill() end
    end
end

local function pill(effect) return function() player():UsePill(effect, PillColor.PILL_BLUE_BLUE) end end
local function card(c) return function() player():UseCard(c) end end
local function item(i) return function() player():UseActiveItem(i) end end

-- the floor's largest normal room (by shape, then spawns) with goto, and its boss room
local function largest_room()
    local rooms = Game():GetLevel():GetRooms()
    local best, bestScore = nil, -1
    for i = 0, rooms.Size - 1 do
        local c = rooms:Get(i).Data
        if c and c.Type == RoomType.ROOM_DEFAULT then
            local spawns = c.Spawns and c.Spawns.Size or 0
            local area = (c.Shape >= 8) and 4 or ((c.Shape >= 4) and 2 or 1)
            if area * 100 + spawns > bestScore then best, bestScore = c.Variant, area * 100 + spawns end
        end
    end
    if best then
        say(stress.floor .. ": its largest room, d." .. best .. " (8 s)")
        Isaac.ExecuteCommand("goto d." .. best)
    end
end

local function boss_room()
    local rooms = Game():GetLevel():GetRooms()
    for i = 0, rooms.Size - 1 do
        local d = rooms:Get(i)
        if d and d.Data and d.Data.Type == RoomType.ROOM_BOSS then
            say(stress.floor .. ": its boss room (10 s)")
            Game():ChangeRoom(d.SafeGridIndex)
            return
        end
    end
end

-- pause, down to Exit Game, A; on the main menu (Continue highlighted) A once the menu has loaded
local function exit_and_continue()
    stress.exits = stress.exits + 1
    say("Exit to the menu and Continue (" .. stress.exits .. ")")
    stress.waiting, stress.waitedFrom = true, 0
    Isaac.DebugString("isaac360 pad: N4 w40 H4 w30 E4 w300 E4")
end

-- the steps: {update, label or nil, action or nil}; updates run 30 a second and stop in the pause and the menu
local steps, at = {}, 0
local function step(dt, label, action)
    at = at + dt
    steps[#steps + 1] = {at, label, action}
end

-- 1. the known slow rooms (by room number in their floor, the same whatever the layout) and the slow effects
local function slow_room(stage, name, room, seconds)
    step(30, nil, function()
        stress.floor = name
        Isaac.ExecuteCommand("stage " .. stage)
    end)
    step(60, name .. ": room " .. room .. " (" .. seconds .. " s)", command("goto d." .. room))
    step(120, nil, shot(place(name) .. "_" .. room))
    step(seconds * 30 - 120, nil, nil)
end
local function slow_boss(name, seconds)
    step(30, nil, function()
        stress.floor = name
        boss_room()
    end)
    step(90, nil, shot(place(name) .. "_boss"))
    step(seconds * 30 - 90, name .. ": the boss killed (its gibs, 5 s)", kill_all)
    step(150, nil, nil)
end
slow_room("1c", "Downpour", 661, 15)
slow_boss("Downpour", 10)
slow_room("1d", "Dross", 813, 15)
slow_boss("Dross", 10)
step(30, nil, function()
    stress.floor = "Blue Womb"
    Isaac.ExecuteCommand("stage 9")
end)
step(60, nil, function()
    boss_room()
    say("Blue Womb: Hush's fight (25 s)")
end)
step(300, nil, shot("blue_womb_hush"))
step(450, nil, nil)
-- busy rooms: a floor's own enemies, a few of them camo champions, fireplaces, and an effect, 12 s each
local function busy_room(stage, name, room, label, kind, camo, fires, effect, shotName)
    step(30, nil, function()
        stress.floor = name
        Isaac.ExecuteCommand("stage " .. stage)
    end)
    step(60, nil, room and command("goto d." .. room) or largest_room)
    step(30, name .. ": " .. label .. " (12 s)", busy(kind, 10, camo, fires))
    step(30, nil, effect)
    step(90, nil, shot(shotName))
    step(240, nil, nil)
end
busy_room("1c", "Downpour", 661, "camo champions, fireplaces, Retro Vision", EntityType.ENTITY_CLOTTY, 6, 4,
          pill(PillEffect.PILLEFFECT_RETRO_VISION), "busy_downpour_661")
busy_room("1d", "Dross", 813, "camo champions, fireplaces, the Death card", EntityType.ENTITY_GAPER, 6, 4,
          card(Card.CARD_DEATH), "busy_dross_813")
busy_room("3b", "Flooded Caves", nil, "camo champions, the Tower card", EntityType.ENTITY_HOST, 5, 2,
          card(Card.CARD_TOWER), "busy_flooded_caves")
busy_room("1b", "Burning Basement", nil, "champions, fireplaces, a pill", EntityType.ENTITY_GAPER, 4, 6,
          pill(PillEffect.PILLEFFECT_IM_EXCITED), "busy_burning_basement")
step(30, nil, command("stage 1"))
step(60, nil, command("goto d.420"))
step(20, "the Basement's room 420 with twenty Gapers", gapers)
step(60, "the Necronomicon kills them all at once (5 s)", item(CollectibleType.COLLECTIBLE_NECRONOMICON))
step(10, nil, shot("necronomicon"))
step(140, nil, gapers)
step(60, "Mama Mega! (5 s)", item(CollectibleType.COLLECTIBLE_MAMA_MEGA))
step(150, nil, start_room)

-- 2. every floor: its largest room, then its boss room; an Exit and Continue in every third boss fight
local floors = {
    {"1", "Basement"}, {"1a", "Cellar"}, {"1b", "Burning Basement"}, {"1c", "Downpour"}, {"1d", "Dross"},
    {"3", "Caves"}, {"3a", "Catacombs"}, {"3b", "Flooded Caves"}, {"3c", "Mines"}, {"3d", "Ashpit"},
    {"5", "Depths"}, {"5a", "Necropolis"}, {"5b", "Dank Depths"}, {"5c", "Mausoleum"}, {"5d", "Gehenna"},
    {"7", "Womb"}, {"7a", "Utero"}, {"7b", "Scarred Womb"}, {"7c", "Corpse"},
    {"9", "Blue Womb"}, {"10", "Sheol"}, {"10a", "Cathedral"}, {"11", "Dark Room"}, {"11a", "Chest"}, {"12", "the Void"},
}
for k, f in ipairs(floors) do
    step(30, nil, function()
        stress.floor = f[2]
        say(f[2] .. " (" .. k .. " of " .. #floors .. ")")
        Isaac.ExecuteCommand("stage " .. f[1])
    end)
    step(60, nil, largest_room)
    step(120, nil, function() Isaac.DebugString("shot: " .. place(f[2]) .. "_largest") end)
    step(120, nil, start_room)
    step(30, nil, boss_room)
    step(90, nil, function() Isaac.DebugString("shot: " .. place(f[2]) .. "_boss") end)
    if k % 3 == 0 then step(60, nil, exit_and_continue) end
    step(k % 3 == 0 and 300 or 210, nil, start_room)   -- 10 s in the boss room, the picture at 3 s
end

-- 3. three Exits and Continues in a row
for _ = 1, 3 do step(150, nil, exit_and_continue) end

-- 4. Womb II: Mom's Heart (It Lives once it has died eleven times) dies a few seconds after the room is entered, and
-- the player walks into the big chest it leaves: the ending's video, the credits and the way back to the menu
local function heart_room()
    local rooms = Game():GetLevel():GetRooms()
    for i = 0, rooms.Size - 1 do
        local d = rooms:Get(i)
        if d and d.Data and d.Data.Type == RoomType.ROOM_BOSS then
            say("Womb II: Mom's Heart's room (it dies in a few seconds)")
            Game():ChangeRoom(d.SafeGridIndex)
            return
        end
    end
end
step(150, "Womb II, for Mom's Heart and the ending", command("stage 8"))
step(90, nil, heart_room)
step(60, nil, shot("moms_heart"))
step(60, nil, function()
    stress.killing = 240
    Isaac.DebugString("shot: video")                -- the ending's video, 3 s after it starts
end)

isaac360Stress:AddCallback(ModCallbacks.MC_POST_GAME_STARTED, function(_, continued)
    if continued then
        if stress.waiting then
            stress.waiting = false
            say("continued after Exit " .. stress.exits)
            -- the room the Continue returns to, 2 s in (console boots 47 and 53: its top wall missing after one)
            stress.shotAt, stress.shotName = stress.updates + 60, "continue_" .. stress.exits
        end
        return
    end
    if stress.updates >= 0 and Game().Difficulty ~= Difficulty.DIFFICULTY_HARD then
        say("a run on another difficulty: the test stops")
        reset()
        stress.label = ""
        return
    end
    if Game().Difficulty ~= Difficulty.DIFFICULTY_HARD then return end
    if Game():GetSeeds():GetStartSeedString() ~= SEED and stress.seedTries < 3 then
        reset()                                     -- a new run (the first, or after the test): on the test's seed
        stress.seedTries = stress.seedTries + 1
        stress.needSeed = true                      -- the debug console's seed command, at the next update
        return
    end
    reset()
    stress.seedTries = 0
    stress.runs = stress.runs + 1
    stress.updates, stress.step = 0, 1
    say("starting, run " .. stress.runs .. " this session (about 16 minutes; the controller can be put down)")
end)

isaac360Stress:AddCallback(ModCallbacks.MC_POST_UPDATE, function()
    if stress.needSeed then                         -- the new run again on the test's seed (not inside GAME_STARTED)
        stress.needSeed = false
        Isaac.ExecuteCommand("seed " .. SEED)
        return
    end
    if stress.updates < 0 then return end
    if stress.waiting then                          -- until the Continue (updates stop in the pause and the menu)
        stress.waitedFrom = stress.waitedFrom + 1
        if stress.waitedFrom < 600 then return end
        stress.waiting = false                      -- the presses missed (a screen that took no pause)
        say("Exit " .. stress.exits .. " did not happen: going on")
    end
    stress.updates = stress.updates + 1
    if stress.shotAt >= 0 and stress.updates >= stress.shotAt then
        stress.shotAt = -1
        Isaac.DebugString("shot: " .. stress.shotName)
    end
    if stress.killing > 0 then                      -- Mom's Heart's room: its enemies killed, the heart among them
        stress.killing = stress.killing - 1
        local alive = false
        for _, e in ipairs(Isaac.GetRoomEntities()) do
            if e:IsActiveEnemy(false) and e:IsVulnerableEnemy() then
                if e:IsBoss() then stress.killed = true end
                e:Kill()
                alive = true
            end
        end
        -- the scans stop once the heart is dead and nothing is left (each lists every entity, the gibs among them)
        if stress.killed and not alive then stress.killing = 0 end
        if stress.killing == 0 then
            say("done: walk into the big chest for the ending (no damage until the run ends)")
        end
    end
    while stress.step <= #steps and steps[stress.step][1] <= stress.updates do
        local s = steps[stress.step]
        stress.step = stress.step + 1
        if s[2] then say(s[2]) end
        if s[3] then
            local ok, err = pcall(s[3])
            if not ok then say("error: " .. tostring(err)) end
        end
        if stress.waiting then break end            -- the rest after the Continue
    end
end)

isaac360Stress:AddCallback(ModCallbacks.MC_ENTITY_TAKE_DMG, function(_, e)
    if stress.updates >= 0 and e.Type == EntityType.ENTITY_PLAYER then return false end
end)

isaac360Stress:AddCallback(ModCallbacks.MC_POST_RENDER, function()
    if stress.updates >= 0 and stress.label ~= "" then
        Isaac.RenderText("isaac360 stress test: " .. stress.label, 60, 220, 1, 1, 1, 1)
    end
end)
