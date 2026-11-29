-- isaac360 room test (tools/stage_console.py --room-test): a new run on HARD goes to the Depths (stage 5) and visits
-- its room 420 three times, 15 s each: as it is (14 fireplaces, 6 Nulls), without its Nulls, and without its Nulls and
-- fireplaces. Console boot 41 ran that room at 20 ms a frame of game code; on the PC the fireplaces were ~70% of its
-- extra calls and the Nulls ~30%. Then a large room of Downpour (d.647) and one of Dross (d.804), the water floors a
-- player found slow (only their empty start rooms were measured before). Each visit is a room of its own in the log
-- (room lines, ISAAC360_PROFILE=room's profiles and GPU traces), so the console's own costs show. The player takes no
-- damage. Other difficulties are left alone.
-- Appended to an overlay copy of the game's resources/scripts/main.lua in save/overlay.
local isaac360RoomTest = RegisterMod("isaac360 room test", 1)
local roomTest = {updates = -1, label = ""}

local function say(s)
    roomTest.label = s
    Isaac.DebugString("isaac360 room test: " .. s)
end

local function remove(type)
    for _, e in ipairs(Isaac.GetRoomEntities()) do
        if e.Type == type then e:Remove() end
    end
end

local function start_room()
    Game():ChangeRoom(Game():GetLevel():GetStartingRoomIndex())
end

isaac360RoomTest:AddCallback(ModCallbacks.MC_POST_GAME_STARTED, function(_, continued)
    if continued or Game().Difficulty ~= Difficulty.DIFFICULTY_HARD then return end
    roomTest.updates = 0
    say("starting")
end)

isaac360RoomTest:AddCallback(ModCallbacks.MC_POST_UPDATE, function()
    if roomTest.updates < 0 then return end
    roomTest.updates = roomTest.updates + 1
    local u = roomTest.updates
    if u == 30 then
        Isaac.ExecuteCommand("stage 5")                -- the Depths (Repentance+ counts the Basement 1-2, Caves 3-4)
    elseif u == 90 or u == 570 or u == 1050 then
        Isaac.ExecuteCommand("goto d.420")             -- from the start room (from the debug room it goes back there)
        if u == 90 then say("the Depths' room 420 as it is (15 s)") end
    elseif u == 540 or u == 1020 or u == 1500 or u == 2040 or u == 2580 then
        start_room()
    elseif u == 600 then
        remove(EntityType.ENTITY_NULLS)
        say("without its Nulls (15 s)")
    elseif u == 1080 then
        remove(EntityType.ENTITY_NULLS)
        remove(EntityType.ENTITY_FIREPLACE)
        say("without its Nulls and fireplaces (15 s)")
    elseif u == 1530 then
        Isaac.ExecuteCommand("stage 1c")               -- Downpour
    elseif u == 1590 then
        Isaac.ExecuteCommand("goto d.647")             -- its large L room (49 spawns)
        say("Downpour's room 647 (15 s)")
    elseif u == 2070 then
        Isaac.ExecuteCommand("stage 1d")               -- Dross
    elseif u == 2130 then
        Isaac.ExecuteCommand("goto d.804")             -- its large L room (64 spawns)
        say("Dross' room 804 (15 s)")
    elseif u == 2590 then
        say("done: play on as you like")
    elseif u == 2730 then
        roomTest.updates = -1
        roomTest.label = ""
    end
end)

isaac360RoomTest:AddCallback(ModCallbacks.MC_ENTITY_TAKE_DMG, function(_, e)
    if roomTest.updates >= 0 and e.Type == EntityType.ENTITY_PLAYER then return false end
end)

isaac360RoomTest:AddCallback(ModCallbacks.MC_POST_RENDER, function()
    if roomTest.label ~= "" then Isaac.RenderText("isaac360 room test: " .. roomTest.label, 60, 220, 1, 1, 1, 1) end
end)
