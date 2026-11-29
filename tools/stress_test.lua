-- isaac360 stress test (tools/stage_console.py --stress-test): a new run on HARD plays itself for ~15 minutes, so the
-- console can be left alone with it, its step on the screen and in the log ("isaac360 stress test: ..."):
--   1. the Basement's room 420 with ten Gapers, again and again, under pills (Bad Trip first), cards and active items
--      with screen effects; an Exit to the menu and Continue in the middle of the effects (no Wavy Cap: its
--      distortion stayed on through every floor after it and was in all the later rooms' numbers, console boot 44);
--   2. every floor and alternate floor from the Basement to the Void: each floor's largest room for 8 s, then its boss
--      room for 10 s, with an Exit and Continue in every third boss fight;
--   3. three Exits and Continues in a row;
--   4. Womb II: Mom's Heart's room, the heart killed after a few seconds; then the player walks into the big chest it
--      leaves, for the ending's video, the credits and the way back to the menu (no damage until the run ends).
-- The Exits go through the pad: the script prints the presses ("isaac360 pad: ...", shims_input.cpp: pause, down to
-- Exit Game, A, then A on the main menu's Continue), since the game's Lua runs only in a run. The game's own log and the
-- runtime's memory lines show what each step cost. The player takes no damage until the end. Other difficulties are
-- left alone. Appended to an overlay copy of the game's resources/scripts/main.lua in save/overlay.
local isaac360Stress = RegisterMod("isaac360 stress test", 1)
local stress = {updates = -1, step = 0, label = "", waiting = false, waitedFrom = 0, exits = 0, killing = 0,
                killed = false}

local function say(s)
    stress.label = s
    Isaac.DebugString("isaac360 stress test: " .. s)
end

local function player() return Isaac.GetPlayer(0) end
local function command(c) return function() Isaac.ExecuteCommand(c) end end
local function start_room() Game():ChangeRoom(Game():GetLevel():GetStartingRoomIndex()) end

-- the Basement's room 420 has no enemies of its own: ten Gapers across its middle
local function gapers()
    local room = Game():GetRoom()
    local centre = room:GetGridIndex(room:GetCenterPos())
    for i = 1, 10 do
        Isaac.Spawn(EntityType.ENTITY_GAPER, 0, 0, room:GetGridPosition(centre + (i - 5) * 2), Vector(0, 0), nil)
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

-- 1. effects in a busy room
local effects = {
    {"Bad Trip", pill(PillEffect.PILLEFFECT_BAD_TRIP)},
    {"Retro Vision", pill(PillEffect.PILLEFFECT_RETRO_VISION)},
    {"Bad Gas", pill(PillEffect.PILLEFFECT_BAD_GAS)},
    {"Explosive Diarrhea", pill(PillEffect.PILLEFFECT_EXPLOSIVE_DIARRHEA)},
    {"Lemon Party", pill(PillEffect.PILLEFFECT_LEMON_PARTY)},
    {"Feels Like I'm Walking on Sunshine", pill(PillEffect.PILLEFFECT_SUNSHINE)},
    {"One Makes You Larger", pill(PillEffect.PILLEFFECT_LARGER)},
    {"Pretty Fly", pill(PillEffect.PILLEFFECT_PRETTY_FLY)},
    {"Infested!", pill(PillEffect.PILLEFFECT_INFESTED_EXCLAMATION)},
    {"Experimental Treatment", pill(PillEffect.PILLEFFECT_EXPERIMENTAL)},
    {"exit", exit_and_continue},
    {"the Death card", card(Card.CARD_DEATH)},
    {"the Tower card", card(Card.CARD_TOWER)},
    {"the Sun card", card(Card.CARD_SUN)},
    {"the Chariot card", card(Card.CARD_CHARIOT)},
    {"the Necronomicon", item(CollectibleType.COLLECTIBLE_NECRONOMICON)},
    {"Shoop da Whoop!", item(CollectibleType.COLLECTIBLE_SHOOP_DA_WHOOP)},
    {"Mega Blast", item(CollectibleType.COLLECTIBLE_MEGA_BLAST)},
    {"the Anarchist Cookbook", item(CollectibleType.COLLECTIBLE_ANARCHIST_COOKBOOK)},
    {"the Book of Revelations", item(CollectibleType.COLLECTIBLE_BOOK_OF_REVELATIONS)},
    {"Monstro's Tooth", item(CollectibleType.COLLECTIBLE_MONSTROS_TOOTH)},
    {"Mama Mega!", item(CollectibleType.COLLECTIBLE_MAMA_MEGA)},
}
step(30, nil, command("goto d.420"))
step(20, "the Basement's room 420 with ten Gapers", gapers)
for i, e in ipairs(effects) do
    if e[1] == "exit" then
        step(120, nil, e[2])
    else
        if i % 4 == 0 then                          -- the Gapers again, in the room afresh
            step(60, nil, start_room)
            step(30, nil, command("goto d.420"))
            step(20, nil, gapers)
        end
        step(150, e[1] .. " with ten Gapers (5 s)", e[2])
    end
end
step(300, nil, start_room)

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
    step(240, nil, start_room)
    step(30, nil, boss_room)
    if k % 3 == 0 then step(150, nil, exit_and_continue) end
    step(300, nil, start_room)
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
step(120, nil, function() stress.killing = 240 end)

isaac360Stress:AddCallback(ModCallbacks.MC_POST_GAME_STARTED, function(_, continued)
    if continued then
        if stress.waiting then
            stress.waiting = false
            say("continued after Exit " .. stress.exits)
        end
        return
    end
    if stress.updates ~= -1 then                    -- a new run in the middle: the test stops
        if stress.updates >= 0 then say("a new run began instead of a Continue: the test stops") end
        stress.updates, stress.label = -2, ""
        return
    end
    if Game().Difficulty ~= Difficulty.DIFFICULTY_HARD then return end
    stress.updates, stress.step = 0, 1
    say("starting (about 15 minutes; the controller can be put down)")
end)

isaac360Stress:AddCallback(ModCallbacks.MC_POST_UPDATE, function()
    if stress.updates < 0 then return end
    if stress.waiting then                          -- until the Continue (updates stop in the pause and the menu)
        stress.waitedFrom = stress.waitedFrom + 1
        if stress.waitedFrom < 600 then return end
        stress.waiting = false                      -- the presses missed (a screen that took no pause)
        say("Exit " .. stress.exits .. " did not happen: going on")
    end
    stress.updates = stress.updates + 1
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
