-- isaac360 room test (tools/stage_console.py --room-test): a new run on HARD visits busy rooms, each a room of its own
-- in the log (room lines; ISAAC360_PROFILE=room's profiles, GPU traces and effect lines), its name on the screen:
--   the Depths' room 420 (console boot 41's slow room: 14 fireplaces, 6 Nulls; game code 20 ms a frame) as it is,
--   without its Nulls, and without its fireplaces too (on the PC the fireplaces were ~70% of its extra calls);
--   large rooms of Downpour (d.647), Dross (d.804), the Burning Basement (d.112) and the Flooded Caves (d.445);
--   the Basement's room 420 with ten Gapers: as it is, with a pill's bloom, with Mama Mega!'s explosions, with Retro
--   Vision's pixelation, and with Wavy Cap's wobble (last: it stays for the floor) on top.
-- About three minutes. The player takes no damage. Other difficulties are left alone. Appended to an overlay copy of
-- the game's resources/scripts/main.lua in save/overlay.
local isaac360RoomTest = RegisterMod("isaac360 room test", 1)
local roomTest = {updates = -1, label = "", step = 0}

local function say(s)
    roomTest.label = s
    Isaac.DebugString("isaac360 room test: " .. s)
end

local function remove(type)
    for _, e in ipairs(Isaac.GetRoomEntities()) do
        if e.Type == type then e:Remove() end
    end
end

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

-- {update, label or nil, action or nil}: 30 updates a second; each goto from the start room (from a debug room it
-- goes back to the start room)
local steps = {
    {30, nil, command("stage 5")},                     -- the Depths (Repentance+ counts the Basement 1-2, Caves 3-4)
    {90, "the Depths' room 420 as it is (15 s)", command("goto d.420")},
    {540, nil, start_room},
    {570, nil, command("goto d.420")},
    {600, "the Depths' room 420 without its Nulls (15 s)", function() remove(EntityType.ENTITY_NULLS) end},
    {1020, nil, start_room},
    {1050, nil, command("goto d.420")},
    {1080, "the Depths' room 420 without its Nulls and fireplaces (15 s)", function()
        remove(EntityType.ENTITY_NULLS)
        remove(EntityType.ENTITY_FIREPLACE)
    end},
    {1500, nil, start_room},
    {1530, nil, command("stage 1c")},
    {1590, "Downpour's room 647 (15 s)", command("goto d.647")},
    {2040, nil, start_room},
    {2070, nil, command("stage 1d")},
    {2130, "Dross' room 804 (15 s)", command("goto d.804")},
    {2580, nil, start_room},
    {2610, nil, command("stage 1b")},
    {2670, "the Burning Basement's room 112 (12 s)", command("goto d.112")},
    {3030, nil, start_room},
    {3060, nil, command("stage 3b")},
    {3120, "the Flooded Caves' room 445 (12 s)", command("goto d.445")},
    {3480, nil, start_room},
    {3510, nil, command("stage 1")},
    {3570, nil, command("goto d.420")},
    {3590, "the Basement's room 420 with ten Gapers (10 s)", gapers},
    {3870, nil, start_room},
    {3900, nil, command("goto d.420")},
    {3920, nil, gapers},
    {3930, "the Basement's room 420, ten Gapers and a pill's bloom (8 s)", function(p)
        p:UsePill(PillEffect.PILLEFFECT_BAD_TRIP, PillColor.PILL_BLUE_BLUE)
    end},
    {4170, nil, start_room},
    {4200, nil, command("goto d.420")},
    {4220, nil, gapers},
    {4230, "the Basement's room 420, ten Gapers and Mama Mega! (8 s)", function(p)
        p:UseActiveItem(CollectibleType.COLLECTIBLE_MAMA_MEGA)
    end},
    {4470, nil, start_room},
    {4500, nil, command("goto d.420")},
    {4520, nil, gapers},
    {4530, "the Basement's room 420, ten Gapers and Retro Vision (10 s)", function(p)
        p:UsePill(PillEffect.PILLEFFECT_RETRO_VISION, PillColor.PILL_BLUE_BLUE)
    end},
    {4830, nil, start_room},
    {4860, nil, command("goto d.420")},
    {4880, nil, gapers},
    {4890, "the Basement's room 420, ten Gapers and Wavy Cap (10 s; it stays for this floor)", function(p)
        p:UseActiveItem(CollectibleType.COLLECTIBLE_WAVY_CAP)
    end},
    {5190, "done: play on as you like", start_room},
}

isaac360RoomTest:AddCallback(ModCallbacks.MC_POST_GAME_STARTED, function(_, continued)
    if continued or Game().Difficulty ~= Difficulty.DIFFICULTY_HARD then return end
    roomTest.updates, roomTest.step = 0, 1
    say("starting (about three minutes)")
end)

isaac360RoomTest:AddCallback(ModCallbacks.MC_POST_UPDATE, function()
    if roomTest.updates < 0 then return end
    roomTest.updates = roomTest.updates + 1
    while roomTest.step <= #steps and steps[roomTest.step][1] <= roomTest.updates do
        local s = steps[roomTest.step]
        roomTest.step = roomTest.step + 1
        if s[2] then say(s[2]) end
        if s[3] then
            local ok, err = pcall(s[3], Isaac.GetPlayer(0))
            if not ok then say("error: " .. tostring(err)) end
        end
    end
    if roomTest.step > #steps and roomTest.updates > steps[#steps][1] + 150 then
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
