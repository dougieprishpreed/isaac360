-- isaac360 effects test (tools/stage_console.py --effects-test): each NEW run on NORMAL starts with a tour of the effects
-- the console draws with its own shaders, one every eight seconds, its name on the screen and the player unhurt:
-- a pill (bloom), Retro Vision (pixelation), Wavy Cap (the wobble), the Death card (smoke over the room), the Tower
-- card and Mama Mega! (explosions, shockwaves), then the floors with water and heat (Downpour, Dross, Burning
-- Basement, Flooded Caves). It ends on Basement I with pills and cards on the floor to try by hand (and the Filter
-- option to try in the options). A continued run is left alone. Appended to an overlay copy of the game's
-- resources/scripts/main.lua in save/overlay; staging without --effects-test removes it.
local isaac360EffectsTest = RegisterMod("isaac360 effects test", 1)
local tour = {updates = -1, label = "", step = 0}

local function say(s)
    tour.label = s
    Isaac.DebugString("isaac360 effects test: " .. s)
end

local function spawn_pill(effect, x, y)
    local pool = Game():GetItemPool()
    local color = pool:ForceAddPillEffect(effect)
    pool:IdentifyPill(color)
    Isaac.Spawn(EntityType.ENTITY_PICKUP, PickupVariant.PICKUP_PILL, color,
        Isaac.GetFreeNearPosition(Vector(x, y), 0), Vector(0, 0), nil)
end

local function spawn_card(card, x, y)
    Isaac.Spawn(EntityType.ENTITY_PICKUP, PickupVariant.PICKUP_TAROTCARD, card,
        Isaac.GetFreeNearPosition(Vector(x, y), 0), Vector(0, 0), nil)
end

-- {update, label, action}: the updates run 30 a second
local steps = {
    {60, "a pill: bloom", function(p) p:UsePill(PillEffect.PILLEFFECT_BAD_TRIP, PillColor.PILL_BLUE_BLUE) end},
    {300, "Retro Vision: pixelation", function(p) p:UsePill(PillEffect.PILLEFFECT_RETRO_VISION, PillColor.PILL_BLUE_BLUE) end},
    {540, "Wavy Cap: the wobble", function(p) p:UseActiveItem(CollectibleType.COLLECTIBLE_WAVY_CAP) end},
    {570, nil, function(p) p:UseActiveItem(CollectibleType.COLLECTIBLE_WAVY_CAP) end},
    {600, nil, function(p) p:UseActiveItem(CollectibleType.COLLECTIBLE_WAVY_CAP) end},
    {840, "the Death card: smoke", function(p) p:UseCard(Card.CARD_DEATH) end},
    {1080, "the Tower card: explosions", function(p) p:UseCard(Card.CARD_TOWER) end},
    {1320, "Mama Mega!: the room explodes", function(p) p:UseActiveItem(CollectibleType.COLLECTIBLE_MAMA_MEGA) end},
    {1560, "Downpour I: water", function() Isaac.ExecuteCommand("stage 1c") end},
    {1800, "Dross I: water", function() Isaac.ExecuteCommand("stage 1d") end},
    {2040, "Burning Basement I: heat", function() Isaac.ExecuteCommand("stage 1b") end},
    {2280, "Flooded Caves I: water", function() Isaac.ExecuteCommand("stage 3b") end},
    {2520, "back to Basement I: pills and cards to try", function() Isaac.ExecuteCommand("stage 1") end},
    {2580, nil, function(p)
        spawn_pill(PillEffect.PILLEFFECT_BAD_TRIP, 200, 200)
        spawn_pill(PillEffect.PILLEFFECT_RETRO_VISION, 260, 200)
        spawn_pill(PillEffect.PILLEFFECT_IM_EXCITED, 320, 200)
        spawn_card(Card.CARD_DEATH, 380, 200)
        spawn_card(Card.CARD_TOWER, 440, 200)
        p:AddCollectible(CollectibleType.COLLECTIBLE_WAVY_CAP)
    end},
    {2700, "done: the run is yours (no more invulnerability)", nil},
}

isaac360EffectsTest:AddCallback(ModCallbacks.MC_POST_GAME_STARTED, function(_, continued)
    if continued or Game().Difficulty ~= Difficulty.DIFFICULTY_NORMAL then return end
    tour.updates, tour.step = 0, 1
    say("starting: eight seconds an effect")
end)

isaac360EffectsTest:AddCallback(ModCallbacks.MC_POST_UPDATE, function()
    if tour.updates < 0 then return end
    tour.updates = tour.updates + 1
    while tour.step <= #steps and steps[tour.step][1] <= tour.updates do
        local s = steps[tour.step]
        tour.step = tour.step + 1
        if s[2] then say(s[2]) end
        if s[3] then
            local ok, err = pcall(s[3], Isaac.GetPlayer(0))
            if not ok then say("error: " .. tostring(err)) end
        end
    end
    if tour.step > #steps and tour.updates > steps[#steps][1] + 240 then tour.updates = -1 end
end)

isaac360EffectsTest:AddCallback(ModCallbacks.MC_POST_RENDER, function()
    if tour.updates >= 0 then Isaac.RenderText("effects test: " .. tour.label, 60, 220, 1, 1, 1, 1) end
end)

isaac360EffectsTest:AddCallback(ModCallbacks.MC_ENTITY_TAKE_DMG, function(_, entity)
    if tour.updates >= 0 and tour.step <= #steps and entity.Type == EntityType.ENTITY_PLAYER then return false end
end, EntityType.ENTITY_PLAYER)
