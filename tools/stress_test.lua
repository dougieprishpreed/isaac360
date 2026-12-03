-- isaac360 stress test (tools/stage_console.py --stress-test): the builds and rooms veteran players name as the ones
-- that slow the game on the PC, each played for 10 s so its cost on the console is measured alike:
--   lasers (Brimstone, Technology, Tech X, Technology 2/Tech.5/Jacob's Ladder/Tech Zero, Trisagion), tear storms and
--   splitting chains (Soy and Almond Milk, Cricket's Body/The Parasite/Haemolacria/Lachryphagy/Compound Fracture,
--   Godhead with Dead Onion), Ludovico and Mom's Knife builds, Ipecac, bomb tears (Dr. Fetus with every bomb item),
--   Epic Fetus, C Section, Spirit Sword, a familiar army, a room crowded with enemies (and Brimstone through one),
--   Downpour's rain alone, with its Bubbles, Blurbs and Bloaties, with a crowd of its enemies and Brimstone, with
--   fireplaces and a crowd and Technology, and its boss's fight; the Secret Exit opening beside a boss's item; mass
--   death (a crowd cleared by the Necronomicon, the Death card and Mama Mega!); Mom's death and Mom's Heart's, with
--   their gibs; and last the ending: the big chest opened, its video and the credits.
-- Items come as the debug console gives them, unlocked or not. A new run, Normal or Hard (then seed GXX8 62M6), starts
-- it; the player is unhurt and fires to the right: held down for tears and lasers, pressed and let go for the weapons
-- that fire when let go (Brimstone, Tech X, Mom's Knife, Epic Fetus, Spirit Sword; each press as long as the last
-- one's beam, throw, rocket or sword beam showed it needs), at targets that never die (pinned, their health filled
-- each update) or, where the enemies are the point, at waves that do. Each scenario's 10 s lie between "audit: <name>"
-- and "audit: between": isaac360.log gets their line (the game's work and the GPU's a frame, average and worst, and
-- the frames' own time and rate); "count: on"/"count: off" frame them for the PC's ISAAC360_COUNT_CALLS=mark, and
-- "shot: stress_<id>" keeps a picture of each as it ends. The ending's window, where no script runs, closes by itself
-- after its 5400 frames ("[5400 frames]"). ~9 minutes, then the credits. Appended to an overlay copy of the game's
-- resources/scripts/main.lua in save/overlay.
local isaac360Stress = RegisterMod("isaac360 stress test", 1)
local C = CollectibleType
local S = {updates = -1, step = 0, label = "", seedTries = 0, needSeed = false, runs = 0, given = {}, targets = {},
           waves = nil, waveEvery = 0, waveAt = 0, blasts = nil, blastAfter = 0, blastNext = 1, keepBoss = false,
           killing = 0, killedBoss = false}
local SEED = "GXX8 62M6"
local HOLD = 300                                    -- updates each scenario is measured: 10 s
local ONLY = nil                                    -- a scenario id ("s28"): the run starts there (trying one out)

local function say(s)
    S.label = s
    Isaac.DebugString("isaac360 stress test: " .. s)
end
local function player() return Isaac.GetPlayer(0) end
local function command(c) return function() Isaac.ExecuteCommand(c) end end

-- the room's floor positions by grid offset from its centre
local function at(dx, dy)
    local room = Game():GetRoom()
    local centre = room:GetGridIndex(room:GetCenterPos())
    return room:GetGridPosition(centre + dx + dy * room:GetGridWidth())
end

-- the last scenario's items taken back (and its familiars with them)
local function take_items()
    local p = player()
    for _, id in ipairs(S.given) do
        for _ = 1, 4 do
            if not p:HasCollectible(id) then break end
            p:RemoveCollectible(id)
        end
    end
    S.given = {}
    p:AddCacheFlags(CacheFlag.CACHE_ALL)
    p:EvaluateItems()
end
local function give_items(items)
    local p = player()
    for _, id in ipairs(items) do
        p:AddCollectible(id, 0, false)
        S.given[#S.given + 1] = id
    end
    p:AddCacheFlags(CacheFlag.CACHE_ALL)
    p:EvaluateItems()
end

-- targets that never die: pinned to the room's right side, their health filled each update
local function spawn_targets(n)
    S.targets = {}
    for i = 1, n do
        local pos = at(5, i - 1 - math.floor(n / 2))
        local e = Isaac.Spawn(EntityType.ENTITY_FATTY, 0, 0, pos, Vector(0, 0), nil)
        S.targets[#S.targets + 1] = {e = e, pos = pos}
    end
end
-- a wave of enemies that do die, spread over the room's right two thirds
local function spawn_wave(list)
    local k = 0
    for _, w in ipairs(list) do
        for _ = 1, w[3] do
            k = k + 1
            local dx, dy = 1 + (k * 3) % 6, (k * 5) % 7 - 3
            Isaac.Spawn(w[1], w[2], 0, at(dx, dy), Vector(0, 0), nil)
        end
    end
end
local function clear_room()
    for _, e in ipairs(Isaac.GetRoomEntities()) do
        if e.Type ~= EntityType.ENTITY_PLAYER and (e:IsEnemy() or e.Type == EntityType.ENTITY_TEAR or
                e.Type == EntityType.ENTITY_PROJECTILE or e.Type == EntityType.ENTITY_BOMB or
                e.Type == EntityType.ENTITY_LASER or e.Type == EntityType.ENTITY_KNIFE) then
            e:Remove()
        end
    end
    S.targets, S.waves, S.blasts, S.keepBoss, S.killing, S.killType = {}, nil, nil, false, 0, nil
end
-- lit fireplaces along the room's top and bottom rows, out of the line of fire
local function spawn_fireplaces(n)
    for i = 1, n do
        local dx, dy = -3 + ((i - 1) % 4) * 2, i % 2 == 1 and -3 or 3
        Isaac.Spawn(EntityType.ENTITY_FIREPLACE, 0, 0, at(dx, dy), Vector(0, 0), nil)
    end
end
-- the level's boss room
local function goto_boss()
    local rooms = Game():GetLevel():GetRooms()
    for i = 0, rooms.Size - 1 do
        local d = rooms:Get(i)
        if d and d.Data and d.Data.Type == RoomType.ROOM_BOSS then Game():ChangeRoom(d.SafeGridIndex) return end
    end
    say("no boss room on this floor")
end
-- the room's enemies killed each update (S.killing updates at most) until its boss is dead and nothing is left: a
-- boss's death as when the player wins (Mom's Heart is out of reach in the ceiling at times; the enemies it calls go)
local function kill_update()
    if S.killing <= 0 then return end
    S.killing = S.killing - 1
    local alive = false
    for _, e in ipairs(Isaac.GetRoomEntities()) do
        -- a spawned boss goes even while it is out of sight (Mom between her stomps is no vulnerable enemy)
        if (e:IsActiveEnemy(false) and e:IsVulnerableEnemy()) or (S.killType and e.Type == S.killType and not e:IsDead()) then
            if e:IsBoss() or e.Type == S.killType then S.killedBoss = true end
            e:Kill()
            alive = true
        end
    end
    if S.killedBoss and not alive then S.killing = 0 end
end

-- The fire button (the right stick pushed right, a pad macro beside the controller). The macro counts frames shown
-- and the game updates 30 times a second, so a press of N updates is N times the frames shown an update, measured.
local R = {renders = 0, last = 0, rate = 2}
local F = {mode = nil, hold = 20, state = "press", releaseAt = 0, checkAt = 0, fired = false, shots = 0, presses = 0}
local function pad(s) Isaac.DebugString("isaac360 pad: " .. s) end
local function from_player(e)
    local p = e.Parent or e.SpawnerEntity
    return e.SpawnerType == EntityType.ENTITY_PLAYER or (p ~= nil and p.Type == EntityType.ENTITY_PLAYER)
end
-- what shows a release fired: the player's new beam, a thrown knife, a rocket, a sword's beam (registered only while
-- "charge" fires, so the other scenarios' many lasers and tears call no Lua)
local function on_laser(_, l) if l.FrameCount <= 2 and from_player(l) then F.fired = true end end
local function on_knife(_, k) if k:IsFlying() and from_player(k) then F.fired = true end end
local function on_fired() F.fired = true end
local watching = false
local function watch(on)
    if on == watching then return end
    watching = on
    if on then
        isaac360Stress:AddCallback(ModCallbacks.MC_POST_LASER_UPDATE, on_laser)
        isaac360Stress:AddCallback(ModCallbacks.MC_POST_KNIFE_UPDATE, on_knife)
        isaac360Stress:AddCallback(ModCallbacks.MC_POST_EFFECT_INIT, on_fired, EffectVariant.ROCKET)
        isaac360Stress:AddCallback(ModCallbacks.MC_POST_TEAR_INIT, on_fired, TearVariant.SWORD_BEAM)
        isaac360Stress:AddCallback(ModCallbacks.MC_POST_TEAR_INIT, on_fired, TearVariant.TECH_SWORD_BEAM)
    else
        isaac360Stress:RemoveCallback(ModCallbacks.MC_POST_LASER_UPDATE, on_laser)
        isaac360Stress:RemoveCallback(ModCallbacks.MC_POST_KNIFE_UPDATE, on_knife)
        isaac360Stress:RemoveCallback(ModCallbacks.MC_POST_EFFECT_INIT, on_fired)
        isaac360Stress:RemoveCallback(ModCallbacks.MC_POST_TEAR_INIT, on_fired)
    end
end
-- "hold": pushed until let go. "charge": pushed F.hold updates and let go; 4 updates later the hold shrinks if the
-- press fired and grows if it did not, so it settles at the weapon's charge time
local function fire_start(mode)
    F.mode, F.state, F.hold, F.fired, F.shots, F.presses = mode, "press", 20, false, 0, 0
    watch(mode == "charge")
    if mode == "hold" then pad("L60000") end
end
local function fire_stop()
    F.mode = nil
    watch(false)
    pad("clear")
end
local function fire_update()
    if F.mode ~= "charge" then return end
    if F.state == "press" then
        local frames = math.max(1, math.floor(F.hold * R.rate + 0.5))
        F.fired, F.releaseAt, F.state = false, R.renders + frames, "holding"
        F.presses = F.presses + 1
        pad("L" .. frames)
    elseif F.state == "holding" then
        if R.renders >= F.releaseAt then F.state, F.checkAt = "released", S.updates + 4 end
    elseif S.updates >= F.checkAt then
        if F.fired then
            F.shots = F.shots + 1
            F.hold = math.max(3, math.floor(F.hold * 0.85))
        else
            F.hold = math.min(150, math.ceil(F.hold * 1.4) + 2)
        end
        F.state = "press"
    end
end

local steps, total = {}, 0
local function step(dt, label, action)
    total = total + dt
    steps[#steps + 1] = {total, label, action}
end

local CROWD = {{EntityType.ENTITY_ATTACKFLY, 0, 20}, {EntityType.ENTITY_GAPER, 0, 15}, {EntityType.ENTITY_SPIDER, 0, 10},
               {EntityType.ENTITY_CLOTTY, 0, 8}, {EntityType.ENTITY_POOTER, 0, 6}}
local DOWNPOUR = {{EntityType.ENTITY_BUBBLES, 0, 6}, {EntityType.ENTITY_BLURB, 0, 6}, {EntityType.ENTITY_BLOATY, 0, 3}}
local DOWNPOUR_CROWD = {{EntityType.ENTITY_BUBBLES, 0, 6}, {EntityType.ENTITY_BLURB, 0, 6},
                        {EntityType.ENTITY_BLOATY, 0, 3}, {EntityType.ENTITY_DRIP, 0, 8},
                        {EntityType.ENTITY_SPLURT, 0, 6}, {EntityType.ENTITY_WRAITH, 0, 3}}
-- what clears a room at once, in turn
local BLASTS = {
    {"the Necronomicon", function() player():UseActiveItem(C.COLLECTIBLE_NECRONOMICON, 0, -1) end},
    {"the Death card", function() player():UseCard(Card.CARD_DEATH, 0) end},
    {"Mama Mega!", function() player():UseActiveItem(C.COLLECTIBLE_MAMA_MEGA, 0, -1) end},
}

-- each scenario: its name, the items given, how the player fires (hold unless "charge"), and how its room is filled
-- (targets: pinned undying Fatties; wave: a wave of mortal enemies again every waveEvery updates); room and stage
-- when not the Basement's empty room 420
local SCENARIOS = {
    {"s01 no items (the baseline)", {}, targets = 5},
    {"s02 a crowded room: 59 enemies a wave, no items", {}, wave = CROWD, waveEvery = 120},
    {"s03 Brimstone + Inner Eye + 20/20 + Mutant Spider", {C.COLLECTIBLE_BRIMSTONE, C.COLLECTIBLE_INNER_EYE,
        C.COLLECTIBLE_20_20, C.COLLECTIBLE_MUTANT_SPIDER}, fire = "charge", targets = 5},
    {"s04 Brimstone with brimstone familiars (Lil Brimstone, 2 Incubus, Twisted Pair, BFFS!)",
        {C.COLLECTIBLE_BRIMSTONE, C.COLLECTIBLE_LIL_BRIMSTONE, C.COLLECTIBLE_INCUBUS, C.COLLECTIBLE_INCUBUS,
         C.COLLECTIBLE_TWISTED_PAIR, C.COLLECTIBLE_BFFS}, fire = "charge", targets = 5},
    {"s05 Technology + Mutant Spider + 20/20 + Soy Milk", {C.COLLECTIBLE_TECHNOLOGY, C.COLLECTIBLE_MUTANT_SPIDER,
        C.COLLECTIBLE_20_20, C.COLLECTIBLE_SOY_MILK}, targets = 5},
    {"s06 Tech X + Brimstone + Mutant Spider", {C.COLLECTIBLE_TECH_X, C.COLLECTIBLE_BRIMSTONE,
        C.COLLECTIBLE_MUTANT_SPIDER}, fire = "charge", targets = 5},
    {"s07 Technology 2 + Tech.5 + Jacob's Ladder + Tech Zero + Soy Milk + 20/20", {C.COLLECTIBLE_TECHNOLOGY_2,
        C.COLLECTIBLE_TECH_5, C.COLLECTIBLE_JACOBS_LADDER, C.COLLECTIBLE_TECHNOLOGY_ZERO, C.COLLECTIBLE_SOY_MILK,
        C.COLLECTIBLE_20_20}, targets = 5},
    {"s08 Trisagion + Mutant Spider + 20/20 + Soy Milk", {C.COLLECTIBLE_TRISAGION, C.COLLECTIBLE_MUTANT_SPIDER,
        C.COLLECTIBLE_20_20, C.COLLECTIBLE_SOY_MILK}, targets = 5},
    {"s09 a tear storm: Almond Milk + Mutant Spider + 20/20 + The Wiz + Rubber Cement", {C.COLLECTIBLE_ALMOND_MILK,
        C.COLLECTIBLE_MUTANT_SPIDER, C.COLLECTIBLE_20_20, C.COLLECTIBLE_THE_WIZ, C.COLLECTIBLE_RUBBER_CEMENT},
        targets = 5},
    {"s10 splitting tears: Cricket's Body + The Parasite + Haemolacria + Lachryphagy + Compound Fracture + Mutant Spider",
        {C.COLLECTIBLE_CRICKETS_BODY, C.COLLECTIBLE_PARASITE, C.COLLECTIBLE_HAEMOLACRIA, C.COLLECTIBLE_LACHRYPHAGY,
         C.COLLECTIBLE_COMPOUND_FRACTURE, C.COLLECTIBLE_MUTANT_SPIDER}, targets = 5},
    {"s11 Godhead + Dead Onion + Soy Milk + 20/20 + Mutant Spider", {C.COLLECTIBLE_GODHEAD, C.COLLECTIBLE_DEAD_ONION,
        C.COLLECTIBLE_SOY_MILK, C.COLLECTIBLE_20_20, C.COLLECTIBLE_MUTANT_SPIDER}, targets = 5},
    {"s12 Ludovico + Brimstone + Mutant Spider", {C.COLLECTIBLE_LUDOVICO_TECHNIQUE, C.COLLECTIBLE_BRIMSTONE,
        C.COLLECTIBLE_MUTANT_SPIDER}, targets = 5},
    {"s13 Mom's Knife + Brimstone + Tech X + Mutant Spider", {C.COLLECTIBLE_MOMS_KNIFE, C.COLLECTIBLE_BRIMSTONE,
        C.COLLECTIBLE_TECH_X, C.COLLECTIBLE_MUTANT_SPIDER}, fire = "charge", targets = 5},
    {"s14 Ipecac + Mutant Spider + Soy Milk + Toxic Shock", {C.COLLECTIBLE_IPECAC, C.COLLECTIBLE_MUTANT_SPIDER,
        C.COLLECTIBLE_SOY_MILK, C.COLLECTIBLE_TOXIC_SHOCK}, targets = 5},
    {"s15 bomb tears: Dr. Fetus + Bomber Boy + Scatter Bombs + Hot Bombs + Brimstone Bombs + Butt Bombs + Soy Milk",
        {C.COLLECTIBLE_DR_FETUS, C.COLLECTIBLE_BOMBER_BOY, C.COLLECTIBLE_SCATTER_BOMBS, C.COLLECTIBLE_HOT_BOMBS,
         C.COLLECTIBLE_BRIMSTONE_BOMBS, C.COLLECTIBLE_BUTT_BOMBS, C.COLLECTIBLE_SOY_MILK}, targets = 5},
    {"s16 Epic Fetus + Mutant Spider + 20/20", {C.COLLECTIBLE_EPIC_FETUS, C.COLLECTIBLE_MUTANT_SPIDER,
        C.COLLECTIBLE_20_20}, fire = "charge", targets = 5},
    {"s17 C Section + Mutant Spider + 20/20 + Soy Milk", {C.COLLECTIBLE_C_SECTION, C.COLLECTIBLE_MUTANT_SPIDER,
        C.COLLECTIBLE_20_20, C.COLLECTIBLE_SOY_MILK}, targets = 5},
    {"s18 Spirit Sword + Mutant Spider + Tech X", {C.COLLECTIBLE_SPIRIT_SWORD, C.COLLECTIBLE_MUTANT_SPIDER,
        C.COLLECTIBLE_TECH_X}, fire = "charge", targets = 5},
    {"s19 a familiar army: BFFS! + 3 Incubus + Twisted Pair + 8 shooting babies + Soy Milk", {C.COLLECTIBLE_BFFS,
        C.COLLECTIBLE_INCUBUS, C.COLLECTIBLE_INCUBUS, C.COLLECTIBLE_INCUBUS, C.COLLECTIBLE_TWISTED_PAIR,
        C.COLLECTIBLE_BROTHER_BOBBY, C.COLLECTIBLE_SISTER_MAGGY, C.COLLECTIBLE_DEMON_BABY, C.COLLECTIBLE_ROBO_BABY,
        C.COLLECTIBLE_HARLEQUIN_BABY, C.COLLECTIBLE_RAINBOW_BABY, C.COLLECTIBLE_LIL_MONSTRO, C.COLLECTIBLE_LITTLE_STEVEN,
        C.COLLECTIBLE_SOY_MILK}, targets = 5},
    {"s20 Brimstone + Mutant Spider + 20/20 through a crowded room (59 enemies a wave)", {C.COLLECTIBLE_BRIMSTONE,
        C.COLLECTIBLE_MUTANT_SPIDER, C.COLLECTIBLE_20_20}, fire = "charge", wave = CROWD, waveEvery = 120},
    {"s21 Downpour's rain alone: room 355 (Polyphemus)", {C.COLLECTIBLE_POLYPHEMUS}, stage = "1c", room = "d.355",
        targets = 5},
    {"s22 Downpour's rain with Bubbles, Blurbs and Bloaties: room 355 (Polyphemus)", {C.COLLECTIBLE_POLYPHEMUS},
        stage = "1c", room = "d.355", wave = DOWNPOUR, waveEvery = 150},
}
-- after s23 (their ids follow it, so the earlier ones keep theirs)
local SCENARIOS_2 = {
    {"s24 Downpour's rain with a crowd of its enemies (32 a wave) and Brimstone + Mutant Spider + 20/20",
        {C.COLLECTIBLE_BRIMSTONE, C.COLLECTIBLE_MUTANT_SPIDER, C.COLLECTIBLE_20_20}, fire = "charge", stage = "1c",
        room = "d.355", wave = DOWNPOUR_CROWD, waveEvery = 150},
    {"s25 Downpour's rain, 8 fireplaces and a crowd (59 a wave) with Technology + Soy Milk + 20/20",
        {C.COLLECTIBLE_TECHNOLOGY, C.COLLECTIBLE_SOY_MILK, C.COLLECTIBLE_20_20}, stage = "1c", room = "d.355",
        fireplaces = 8, wave = CROWD, waveEvery = 150},
    {"s26 Downpour's boss fight (its health kept full) with Polyphemus + 20/20",
        {C.COLLECTIBLE_POLYPHEMUS, C.COLLECTIBLE_20_20}, stage = "1c", boss = true},
    {"s27 mass death: a crowd of 59 cleared by the Necronomicon, the Death card and Mama Mega! in turn", {},
        stage = "1", wave = CROWD, waveEvery = 90, blasts = BLASTS, blastAfter = 45},
}

-- the scenarios in turn: the last one's fire let go and its room emptied, its room again (a room line of its own),
-- then its items, enemies and fire; 30 updates later (familiars out, costumes loaded) HOLD measured updates
local function scenario(sc)
    local id = sc[1]:match("^(s%d+)")
    step(30, sc[1], function()
        fire_stop()
        clear_room()
        take_items()
        if sc.stage then Isaac.ExecuteCommand("stage " .. sc.stage) end
    end)
    step(sc.stage and 60 or 10, nil, sc.boss and goto_boss or command("goto " .. (sc.room or "d.420")))
    step(45, nil, function()
        player().Position = at(-5, 0)
        give_items(sc[2])
        if sc.targets then spawn_targets(sc.targets) end
        if sc.fireplaces then spawn_fireplaces(sc.fireplaces) end
        if sc.wave then
            S.waves, S.waveEvery, S.waveAt = sc.wave, sc.waveEvery, S.updates
            S.blasts, S.blastAfter, S.blastNext = sc.blasts, sc.blastAfter or 0, 1
            spawn_wave(sc.wave)
        end
        S.keepBoss = sc.boss or false
        fire_start(sc.fire or "hold")
    end)
    step(30, nil, function()
        Isaac.DebugString("audit: " .. sc[1])
        Isaac.DebugString("count: on")
    end)
    step(HOLD, nil, function()
        Isaac.DebugString("count: off")
        Isaac.DebugString("audit: between")
        if F.mode == "charge" then
            Isaac.DebugString("isaac360 stress test: " .. id .. " fired " .. F.shots .. " of " .. F.presses ..
                              " presses, the last held " .. F.hold .. " updates")
        end
        Isaac.DebugString("shot: stress_" .. id)
    end)
end
for _, sc in ipairs(SCENARIOS) do scenario(sc) end

-- s23: the Secret Exit opening beside the boss's item, as after the Basement's boss in a run with it unlocked
step(30, "s23 the Basement's boss killed, its item and the Secret Exit (Downpour's door) appearing", function()
    fire_stop()
    clear_room()
    take_items()
    Isaac.ExecuteCommand("stage 1")
end)
step(60, nil, goto_boss)
step(90, nil, function()
    Isaac.DebugString("audit: s23 the boss killed, its item and the Secret Exit appearing")
    Isaac.DebugString("count: on")
    for _, e in ipairs(Isaac.GetRoomEntities()) do
        if e:IsActiveEnemy(false) and e:IsVulnerableEnemy() then e:Kill() end
    end
end)
step(60, nil, function() Game():GetRoom():TrySpawnSecretExit(true, true) end)
step(240, nil, function()
    Isaac.DebugString("count: off")
    Isaac.DebugString("audit: between")
    Isaac.DebugString("shot: stress_s23")
end)

for _, sc in ipairs(SCENARIOS_2) do scenario(sc) end

-- s28 and s29: a boss whose death is a big moment, its room's enemies killed until it dies, then HOLD updates of its
-- death, gibs and what follows. Mom is spawned in the Basement's empty room: her first win in her own room, on
-- Depths II, ends the run with the Epilogue (a fresh save's, as the stress test's is at first).
local function boss_death(id, label, stage, spawn)
    step(30, id .. " " .. label, function()
        fire_stop()
        clear_room()
        take_items()
        Isaac.ExecuteCommand("stage " .. stage)
    end)
    step(60, nil, spawn and command("goto d.420") or goto_boss)
    if spawn then
        step(45, nil, function()
            player().Position = at(-5, 0)
            Isaac.Spawn(spawn, 0, 0, at(2, 0), Vector(0, 0), nil)
        end)
    end
    step(90, nil, function()
        Isaac.DebugString("audit: " .. id .. " " .. label)
        Isaac.DebugString("count: on")
        S.killing, S.killedBoss, S.killType = 240, false, spawn
    end)
    step(HOLD, nil, function()
        Isaac.DebugString("count: off")
        Isaac.DebugString("audit: between")
        Isaac.DebugString("shot: stress_" .. id)
    end)
end
boss_death("s28", "Mom killed in the Basement's room 420: her death and its gibs", "1", EntityType.ENTITY_MOM)
boss_death("s29", "Mom's Heart killed on Womb II: its death and its gibs", "8")
-- s30, the last: the big chest Mom's Heart leaves, opened: the run ends with the ending's video and the credits, where
-- no script runs, so its window closes by itself after 5400 frames (90 s)
step(10, "s30 the ending: the big chest opened, its video and the credits (the last; the credits follow)", function()
    for _, e in ipairs(Isaac.GetRoomEntities()) do
        if e.Type == EntityType.ENTITY_PICKUP and e.Variant == PickupVariant.PICKUP_BIGCHEST then
            Isaac.DebugString("audit: s30 the ending: the big chest opened, its video and the credits [5400 frames]")
            Isaac.DebugString("count: on")
            player().Position = e.Position
            return
        end
    end
    say("done: no big chest here, so no ending (the scenarios' lines are in isaac360.log)")
end)

local function reset()
    S.updates, S.step, S.label = -1, 0, ""
    S.given, S.targets, S.waves, S.blasts, S.keepBoss, S.killing = {}, {}, nil, nil, false, 0
    if F.mode then fire_stop() end
end

isaac360Stress:AddCallback(ModCallbacks.MC_POST_GAME_STARTED, function(_, continued)
    Isaac.DebugString("isaac360 stress test: a run started (continued " .. tostring(continued) .. ", difficulty " ..
                      tostring(Game().Difficulty) .. ", seed " .. Game():GetSeeds():GetStartSeedString() .. ")")
    if continued then return end
    -- Normal or Hard alike (the measures don't depend on it); not Greed
    local d = Game().Difficulty
    if d ~= Difficulty.DIFFICULTY_NORMAL and d ~= Difficulty.DIFFICULTY_HARD then
        if S.updates >= 0 then say("a Greed run: the test stops") end
        reset()
        S.label = ""
        return
    end
    if Game():GetSeeds():GetStartSeedString() ~= SEED and S.seedTries < 3 then
        reset()
        S.seedTries = S.seedTries + 1
        S.needSeed = true
        return
    end
    reset()
    S.seedTries = 0
    S.runs = S.runs + 1
    S.updates, S.step = 0, 1
    if ONLY then
        for k, s in ipairs(steps) do
            if s[2] and s[2]:sub(1, #ONLY + 1) == ONLY .. " " then
                S.step, S.updates = k, k > 1 and steps[k - 1][1] or 0
                break
            end
        end
    end
    player():AddBombs(99)
    say("starting, run " .. S.runs .. " this session (about 6 minutes; the controller can be put down)")
end)

isaac360Stress:AddCallback(ModCallbacks.MC_POST_UPDATE, function()
    -- frames shown an update, for the fire button's presses
    local n = R.renders - R.last
    R.last = R.renders
    R.rate = math.max(1, math.min(3, R.rate * 0.95 + n * 0.05))
    if S.needSeed then
        S.needSeed = false
        Isaac.ExecuteCommand("seed " .. SEED)
        return
    end
    if S.updates < 0 then return end
    S.updates = S.updates + 1
    -- the pinned targets: where they were put, at full health
    for _, t in ipairs(S.targets) do
        if t.e:Exists() then
            t.e.HitPoints = t.e.MaxHitPoints
            t.e.Position = t.pos
            t.e.Velocity = Vector(0, 0)
        end
    end
    if S.waves and S.updates - S.waveAt >= S.waveEvery then
        S.waveAt = S.updates
        spawn_wave(S.waves)
    end
    -- the wave cleared at once, by each of the blasts in turn
    if S.waves and S.blasts and S.updates - S.waveAt == S.blastAfter then
        local b = S.blasts[S.blastNext]
        S.blastNext = S.blastNext % #S.blasts + 1
        Isaac.DebugString("isaac360 stress test: " .. b[1])
        b[2]()
    end
    if S.keepBoss then
        for _, e in ipairs(Isaac.GetRoomEntities()) do
            if e:IsBoss() then e.HitPoints = e.MaxHitPoints end
        end
    end
    kill_update()
    while S.step <= #steps and steps[S.step][1] <= S.updates do
        local s = steps[S.step]
        S.step = S.step + 1
        if s[2] then say(s[2]) end
        if s[3] then
            local ok, err = pcall(s[3])
            if not ok then say("error: " .. tostring(err)) end
        end
    end
    fire_update()
end)

isaac360Stress:AddCallback(ModCallbacks.MC_ENTITY_TAKE_DMG, function(_, e)
    if S.updates >= 0 and e.Type == EntityType.ENTITY_PLAYER then return false end
end)

isaac360Stress:AddCallback(ModCallbacks.MC_POST_RENDER, function()
    R.renders = R.renders + 1
    if S.updates >= 0 and S.label ~= "" then
        Isaac.RenderText("isaac360 stress test: " .. S.label, 60, 220, 1, 1, 1, 1)
    end
end)
