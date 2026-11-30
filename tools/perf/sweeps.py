"""Performance sweeps of the whole game's content on the PC (docs/RECOMP_PLAN.md, round 57): every boss of
entities2.xml spawned in turn, and the rooms with the most enemies in each floor's layouts (resources-dlc3/rooms/*.stb)
entered in turn, each in a counted window of the game's calls (ISAAC360_COUNT_CALLS=mark: a Lua "count: on/off"), then
ranked by calls a frame, the console's game ms a frame estimated at ~2,000 calls a ms (calibration: Hush, 57,600 calls a
frame on the PC, 28.6 ms on the console). The lists are made from your game's files into work/ (never committed).

    python tools/perf/sweeps.py scripts                                  work/boss_sweep.lua, work/room_sweep.lua
    python tools/perf/sweeps.py rank <run.log> <frames a window> [top]   (bosses: 720, rooms: 600)

Run a script with the PC harness (a Lua mod appended to main.lua) and ISAAC360_COUNT_CALLS=mark,
ISAAC360_COUNT_SLOW_MS=0, ISAAC360_TRACE_PRINTF_ONLY=probe:,count: so the windows' marks reach the log.
A spawned boss outside its arena and never hurt shows its base cost (Hush: 22,000 calls a frame there).
"""
import os
import re
import struct
import sys

ROOT = os.path.dirname(os.path.dirname(os.path.dirname(os.path.abspath(__file__))))
sys.path.insert(0, os.path.join(ROOT, 'tools', 'recomp'))
from archives import read_archive  # noqa: E402

PACKED = os.path.join(ROOT, 'game', 'resources', 'packed')
STAGE = {'01.basement.stb': ('1', 'Basement'), '02.cellar.stb': ('1a', 'Cellar'),
         '03.burning basement.stb': ('1b', 'Burning Basement'), '04.caves.stb': ('3', 'Caves'),
         '05.catacombs.stb': ('3a', 'Catacombs'), '06.flooded caves.stb': ('3b', 'Flooded Caves'),
         '07.depths.stb': ('5', 'Depths'), '08.necropolis.stb': ('5a', 'Necropolis'),
         '09.dank depths.stb': ('5b', 'Dank Depths'), '10.womb.stb': ('7', 'Womb'), '11.utero.stb': ('7a', 'Utero'),
         '12.scarred womb.stb': ('7b', 'Scarred Womb'), '14.sheol.stb': ('10', 'Sheol'),
         '15.cathedral.stb': ('10a', 'Cathedral'), '16.dark room.stb': ('11', 'Dark Room'),
         '17.chest.stb': ('11a', 'Chest'), '26.the void.stb': ('12', 'The Void'), '27.downpour.stb': ('1c', 'Downpour'),
         '28.dross.stb': ('1d', 'Dross'), '29.mines.stb': ('3c', 'Mines'), '30.ashpit.stb': ('3d', 'Ashpit'),
         '31.mausoleum.stb': ('5c', 'Mausoleum'), '32.gehenna.stb': ('5d', 'Gehenna'), '33.corpse.stb': ('7c', 'Corpse')}


def parse(d):
    """STB1: magic, u32 rooms; a room: u32 type, variant, subtype, u8 difficulty, u16 name length + name, f32 weight,
    u8 width, height, shape, u8 doors, u16 spawns; doors: s16 x, y, u8 exists; spawns: s16 x, y, u8 entries; entries:
    u16 type, variant, subtype, f32 weight. Returns (rooms, bytes read, size)."""
    if d[:4] != b'STB1':
        raise ValueError('not STB1')
    n, = struct.unpack_from('<I', d, 4)
    o = 8
    rooms = []
    for _ in range(n):
        typ, var, sub, diff, nl = struct.unpack_from('<IIIBH', d, o)
        o += 15 + nl
        weight, w, h, shape, doors, spawns = struct.unpack_from('<fBBBBH', d, o)
        o += 10 + 5 * doors
        ents = []
        for _ in range(spawns):
            k = d[o + 4]
            o += 5
            choice = []
            for _ in range(k):
                et, ev, es = struct.unpack_from('<HHH', d, o)
                o += 10
                choice.append((et, ev, es))
            ents.append(choice)
        rooms.append({'type': typ, 'variant': var, 'shape': shape, 'spawns': ents})
    return rooms, o, len(d)


def bosses():
    """(type, variant, name) of each boss id in entities2.xml (Repentance's), Hush added."""
    files = {}
    for a in ('config.a', 'afterbirthp.a', 'repentance.a'):
        files.update(read_archive(os.path.join(PACKED, a), lambda n: n.lower().endswith('entities2.xml')))
    text = (files.get('resources-dlc3/entities2.xml') or list(files.values())[-1]).decode('utf-8', 'replace')
    out, seen = [], set()
    for m in re.finditer(r'<entity\b[^>]*>', text):
        tag = m.group(0)
        boss = re.search(r'\bbossID="(\d+)"', tag)
        name = re.search(r'\bname="([^"]*)"', tag)
        if not boss or boss.group(1) in seen or (name and 'defeated' in name.group(1)):
            continue
        seen.add(boss.group(1))
        typ = int(re.search(r'\bid="(\d+)"', tag).group(1))
        var = re.search(r'\bvariant="(\d+)"', tag)
        out.append((typ, int(var.group(1)) if var else 0, (name.group(1) if name else '?').lstrip('#')))
    if not any(b[0] == 407 for b in out):
        out.append((407, 0, 'HUSH'))
    return out


def heavy_rooms(per_floor=3):
    """(stage command, floor, variant, enemies) of the normal rooms with the most enemy spawns on each floor."""
    files = read_archive(os.path.join(PACKED, 'repentance.a'),
                         lambda n: n.lower().startswith('resources-dlc3/rooms/') and n.lower().endswith('.stb'))
    picks = []
    for name, d in sorted(files.items()):
        base = os.path.basename(name)
        if base not in STAGE or '/greed/' in name.lower():
            continue
        rooms = parse(d)[0]
        scored = []
        for r in rooms:
            if r['type'] != 1:
                continue
            enemies = sum(1 for ch in r['spawns'] if ch and 10 <= ch[0][0] < 1000 and ch[0][0] not in (5, 6, 17))
            scored.append((enemies, r['variant']))
        for enemies, var in sorted(scored, reverse=True)[:per_floor]:
            picks.append((STAGE[base][0], STAGE[base][1], var, enemies))
    return picks


COMMON = r'''
local function say(s) Isaac.DebugString("probe: " .. s) end
m:AddCallback(ModCallbacks.MC_ENTITY_TAKE_DMG, function(_, e)
    if e.Type == EntityType.ENTITY_PLAYER then return false end
end)
'''

BOSS_LUA = r'''-- boss_sweep.lua (tools/perf/sweeps.py): every boss spawned in an empty room in turn, its calls counted for 12 s,
-- its health at 60 then 25% on the way
local m = RegisterMod("boss sweep", 1)
local BOSSES = {
%s
}
''' + COMMON + r'''
local n, started, i, phase, t = -1, false, 1, 0, 0
local function clear()
    for _, e in ipairs(Isaac.GetRoomEntities()) do
        if e.Type ~= EntityType.ENTITY_PLAYER then e:Remove() end
    end
end
local function health(share)
    for _, e in ipairs(Isaac.GetRoomEntities()) do
        if e:IsBoss() and e:IsVulnerableEnemy() then e.HitPoints = e.MaxHitPoints * share end
    end
end
m:AddCallback(ModCallbacks.MC_POST_GAME_STARTED, function() if not started then started = true n = 0 end end)
m:AddCallback(ModCallbacks.MC_POST_UPDATE, function()
    if n < 0 then return end
    n = n + 1
    if n == 30 then Isaac.ExecuteCommand("stage 1") end
    if n == 90 then Isaac.ExecuteCommand("goto d.420") end
    if n < 150 or i > #BOSSES then
        if i > #BOSSES and phase ~= 9 then phase = 9 say("done") end
        return
    end
    t = t + 1
    local b = BOSSES[i]
    if t == 1 then
        clear()
        local room = Game():GetRoom()
        Isaac.GetPlayer(0).Position = room:GetCenterPos() + Vector(0, 120)
        for slot = 0, 7 do local d = room:GetDoor(slot) if d then d:Close(true) end end
        local ok, err = pcall(function() Isaac.Spawn(b[1], b[2], 0, room:GetCenterPos() + Vector(0, -60), Vector(0, 0), nil) end)
        if not ok then say("spawn error " .. b[3] .. " " .. tostring(err)) end
    elseif t == 60 then
        say("boss " .. b[3] .. " " .. b[1] .. "." .. b[2])
        Isaac.DebugString("count: on")
    elseif t == 180 then health(0.6)
    elseif t == 300 then health(0.25)
    elseif t == 420 then
        Isaac.DebugString("count: off")
        local alive = 0
        for _, e in ipairs(Isaac.GetRoomEntities()) do if e:IsBoss() then alive = alive + 1 end end
        say("entities " .. #Isaac.GetRoomEntities() .. ", bosses alive " .. alive)
    elseif t == 430 then
        clear()
        t = 0
        i = i + 1
    end
end)
'''

ROOM_LUA = r'''-- room_sweep.lua (tools/perf/sweeps.py): each floor's rooms with the most enemies entered in turn, calls counted 10 s
local m = RegisterMod("room sweep", 1)
local ROOMS = {
%s
}
''' + COMMON + r'''
local n, started, i, t, stage = -1, false, 1, 0, ""
m:AddCallback(ModCallbacks.MC_POST_GAME_STARTED, function() if not started then started = true n = 0 end end)
m:AddCallback(ModCallbacks.MC_POST_UPDATE, function()
    if n < 0 then return end
    n = n + 1
    if n < 60 then return end
    if i > #ROOMS then
        if t ~= -1 then t = -1 say("done") end
        return
    end
    t = t + 1
    local r = ROOMS[i]
    if t == 1 and r[1] ~= stage then
        stage = r[1]
        Isaac.ExecuteCommand("stage " .. r[1])
    elseif t == 60 then
        Isaac.ExecuteCommand("goto d." .. r[3])
    elseif t == 120 then
        say("room " .. r[2] .. " d." .. r[3] .. " (" .. r[4] .. " enemies in its layout)")
        Isaac.DebugString("count: on")
    elseif t == 420 then
        Isaac.DebugString("count: off")
        say("entities " .. #Isaac.GetRoomEntities())
    elseif t == 430 then
        Game():ChangeRoom(Game():GetLevel():GetStartingRoomIndex())
    elseif t == 460 then
        t = 0
        i = i + 1
    end
end)
'''

LIMITER = {'F_aefe20', 'F_a266a0'}                  # the PC's frame limiter


def windows(path):
    """[label, game calls, entities line, top functions] of each counted window of a sweep's log."""
    lines = open(path, encoding='utf-8', errors='replace').read().splitlines()
    out, label = [], None
    for i, s in enumerate(lines):
        m = re.search(r'probe: (boss|room) (.*)$', s)
        if m:
            label = m.group(1) + ' ' + m.group(2)
        m = re.search(r'probe: entities (.*)$', s)
        if m and out:
            out[-1][2] = m.group(1)
        if 'Lua Debug: count: off' in s and label:
            total, limiter, tops = None, 0.0, []
            for t in lines[i + 1:i + 600]:
                m2 = re.match(r'calls: (\d+) a frame on the main thread', t)
                if m2 and total is None:
                    total = int(m2.group(1))
                m3 = re.match(r'calls:\s+([\d.]+) a frame (F_\w+)', t)
                if m3:
                    if m3.group(2) in LIMITER:
                        limiter += float(m3.group(1))
                    elif len(tops) < 4:
                        tops.append('%s %.0fk' % (m3.group(2), float(m3.group(1)) / 1000))
                if total is not None and (t.startswith('printf>') or 'Lua Debug' in t):
                    break
            if total is not None:
                out.append([label, total - limiter, '', tops])
            label = None
    return out


def rank(path, frames, top):
    w = sorted(windows(path), key=lambda x: -x[1])
    print('%d windows; console game ms a frame ~ PC calls a frame / 2000' % len(w))
    for label, calls, ents, tops in w[:top]:
        per = calls / frames
        print('%6.0f calls a frame  ~%5.1f ms  %-56s %s | %s' % (per, per / 2000, label[:56], ents, ', '.join(tops)))


def main():
    if len(sys.argv) >= 2 and sys.argv[1] == 'scripts':
        os.makedirs(os.path.join(ROOT, 'work'), exist_ok=True)
        b = ',\n'.join('    {%d, %d, "%s"}' % x for x in bosses())
        r = ',\n'.join('    {"%s", "%s", %d, %d}' % x for x in heavy_rooms())
        open(os.path.join(ROOT, 'work', 'boss_sweep.lua'), 'w', newline='\n').write(BOSS_LUA.replace('%s', b, 1))
        open(os.path.join(ROOT, 'work', 'room_sweep.lua'), 'w', newline='\n').write(ROOM_LUA.replace('%s', r, 1))
        print('work/boss_sweep.lua, work/room_sweep.lua')
    elif len(sys.argv) >= 4 and sys.argv[1] == 'rank':
        rank(sys.argv[2], int(sys.argv[3]), int(sys.argv[4]) if len(sys.argv) > 4 else 25)
    else:
        raise SystemExit(__doc__)


if __name__ == '__main__':
    main()
