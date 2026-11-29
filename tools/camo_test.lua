-- isaac360 camouflage test (tools/stage_console.py --camo-test): a new run on HARD goes into the first floor's large
-- room 420 twice: 15 s with eight plain Gapers, then 15 s with eight camouflage champion Gapers (the champion that takes
-- the colour under it). Each visit is a room of its own in the log (room lines, ISAAC360_PROFILE=room's profiles), so the
-- console's cost of the camouflage shows against the same room and enemies without it (console boot 41: a large room
-- of camouflaged enemies ran 20 ms a frame of game code). The player takes no damage. Other difficulties are left
-- alone. Appended to an overlay copy of the game's resources/scripts/main.lua in save/overlay.
local isaac360CamoTest = RegisterMod("isaac360 camouflage test", 1)
local camoTest = {updates = -1, label = ""}

local function say(s)
    camoTest.label = s
    Isaac.DebugString("isaac360 camouflage test: " .. s)
end

local function clear()
    for _, e in ipairs(Isaac.GetRoomEntities()) do
        if e:IsActiveEnemy(false) then e:Remove() end
    end
end

local function spawn(camouflage)
    local room = Game():GetRoom()
    local centre = room:GetGridIndex(room:GetCenterPos())
    for i = 1, 8 do
        local pos = room:GetGridPosition(centre + (i - 4) * 2)
        local npc = Isaac.Spawn(EntityType.ENTITY_GAPER, 0, 0, pos, Vector(0, 0), nil):ToNPC()
        if camouflage then npc:MakeChampion(i, ChampionColor.CAMO, true) end
    end
end

isaac360CamoTest:AddCallback(ModCallbacks.MC_POST_GAME_STARTED, function(_, continued)
    if continued or Game().Difficulty ~= Difficulty.DIFFICULTY_HARD then return end
    camoTest.updates = 0
    say("starting")
end)

isaac360CamoTest:AddCallback(ModCallbacks.MC_POST_UPDATE, function()
    if camoTest.updates < 0 then return end
    camoTest.updates = camoTest.updates + 1
    local u = camoTest.updates
    if u == 30 or u == 550 then
        Isaac.ExecuteCommand("goto d.420")             -- (from the start room: from the debug room it goes back there)
    elseif u == 525 or u == 1045 then
        Game():ChangeRoom(Game():GetLevel():GetStartingRoomIndex())
    elseif u == 60 or u == 580 then
        clear()
    elseif u == 75 then
        spawn(false)
        say("eight plain Gapers (15 s)")
    elseif u == 595 then
        spawn(true)
        say("eight camouflage Gapers (15 s)")
    elseif u == 1060 then
        say("done: play on as you like")
    elseif u == 1200 then
        camoTest.updates = -1
        camoTest.label = ""
    end
end)

isaac360CamoTest:AddCallback(ModCallbacks.MC_ENTITY_TAKE_DMG, function(_, e)
    if camoTest.updates >= 0 and e.Type == EntityType.ENTITY_PLAYER then return false end
end)

isaac360CamoTest:AddCallback(ModCallbacks.MC_POST_RENDER, function()
    if camoTest.label ~= "" then Isaac.RenderText("isaac360 camouflage test: " .. camoTest.label, 60, 220, 1, 1, 1, 1) end
end)
