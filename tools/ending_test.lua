-- isaac360 ending test (tools/stage_console.py --ending-test): a new run on HARD goes to Womb II, into Mom's Heart's
-- room, and the heart dies a few seconds later; open the big chest it leaves for the ending (its video, the credits)
-- and the way back to the menu. (Mom, on Depths II, is not the last fight: her first win shows another cutscene and
-- opens the way to the heart.) The player takes no damage in such a run. Normal runs are left alone (the effects test takes
-- those when it is staged too). Appended to an overlay copy of the game's resources/scripts/main.lua in save/overlay,
-- which the port reads before the game's own; staging without --ending-test removes it.
local isaac360EndingTest = RegisterMod("isaac360 ending test", 1)
local ending = {on = false, updates = -1, label = "", killing = 0, killed = false}

local function say(s)
    ending.label = s
    Isaac.DebugString("isaac360 ending test: " .. s)
end

isaac360EndingTest:AddCallback(ModCallbacks.MC_POST_GAME_STARTED, function(_, continued)
    ending.on = Game().Difficulty == Difficulty.DIFFICULTY_HARD
    if not ending.on or continued then return end
    ending.updates, ending.killing, ending.killed = 0, 0, false
    say("going to Mom's Heart (Womb II)")
end)

isaac360EndingTest:AddCallback(ModCallbacks.MC_POST_UPDATE, function()
    if ending.updates < 0 then return end
    ending.updates = ending.updates + 1
    local u = ending.updates
    if u == 60 then
        Isaac.ExecuteCommand("stage 8")
    elseif u == 150 then
        local rooms = Game():GetLevel():GetRooms()
        for i = 0, rooms.Size - 1 do
            local d = rooms:Get(i)
            if d and d.Data and d.Data.Type == RoomType.ROOM_BOSS then
                say("Mom's Heart's room: it dies in a few seconds")
                Game():ChangeRoom(d.SafeGridIndex)
                break
            end
        end
    elseif u == 270 then
        ending.killing = 240
    end
    if ending.killing > 0 then
        ending.killing = ending.killing - 1
        local alive = false
        for _, e in ipairs(Isaac.GetRoomEntities()) do
            if e:IsActiveEnemy(false) and e:IsVulnerableEnemy() then
                if e:IsBoss() then ending.killed = true end
                e:Kill()
                alive = true
            end
        end
        -- once the heart is dead and nothing is left the scans stop: each makes a table of every entity, the death's
        -- gibs among them, and the console's gib frames carried that on top of the game's own work (boot 33). The
        -- heart is out of reach in the ceiling at times, while the enemies it calls are killed.
        if ending.killed and not alive then ending.killing = 0 end
        if ending.killing == 0 then
            say("open the big chest for the ending")
        end
    end
    if u > 900 then ending.updates = -1 end
end)

isaac360EndingTest:AddCallback(ModCallbacks.MC_POST_RENDER, function()
    if ending.updates >= 0 then Isaac.RenderText("ending test: " .. ending.label, 60, 220, 1, 1, 1, 1) end
end)

isaac360EndingTest:AddCallback(ModCallbacks.MC_ENTITY_TAKE_DMG, function(_, entity)
    if ending.on and entity.Type == EntityType.ENTITY_PLAYER then return false end
end, EntityType.ENTITY_PLAYER)
