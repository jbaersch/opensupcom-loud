-- Squads beside the first army's start, to select, join and send somewhere:
-- a ground squad, an air squad and a fleet (the fleet where the water is
-- nearest), and full stores for both armies, refilled every few seconds.
local ScenarioUtils = import('/lua/sim/ScenarioUtilities.lua')

local SPACING = 4
local TOP_UP_SECONDS = 5

-- blueprint id, count
local LAND = {
    {'uel0201', 20}, -- medium tank
    {'uel0205', 5},  -- mobile anti-air
    {'uel0111', 10}, -- mobile missile launcher
    {'uel0307', 3},  -- mobile shield
    {'uel0105', 4},  -- engineer
}
local AIR = {
    {'uea0102', 10}, -- interceptor
    {'uea0103', 8},  -- bomber
    {'uea0203', 6},  -- gunship
}
local NAVY = {
    {'ues0103', 6},  -- frigate
    {'ues0201', 4},  -- destroyer
    {'ues0202', 2},  -- cruiser
    {'ues0203', 4},  -- submarine
}

function OnPopulate()
    ScenarioUtils.InitializeArmies()
end

local function IsWater(x, z)
    return GetTerrainHeight(x, z) < GetSurfaceHeight(x, z) - 1
end

-- The nearest ring point whose surroundings are all water, so ships can sit in rows.
local function FindWater(centre)
    for radius = 30, 400, 10 do
        for step = 0, 15 do
            local angle = step * math.pi / 8
            local x = centre[1] + radius * math.cos(angle)
            local z = centre[3] + radius * math.sin(angle)
            local clear = true
            for dx = -30, 30, 15 do
                for dz = -30, 30, 15 do
                    if not IsWater(x + dx, z + dz) then clear = false end
                end
            end
            if clear then return {x, 0, z} end
        end
    end
end

local function Place(army, squad, origin, columns, wet)
    local placed, wanted = 0, 0
    for _, entry in squad do
        for i = 1, entry[2] do
            local column = math.mod(wanted, columns)
            local row = math.floor(wanted / columns)
            local x = origin[1] + column * SPACING
            local z = origin[3] + row * SPACING
            wanted = wanted + 1
            if IsWater(x, z) == wet and CreateUnitHPR(entry[1], army, x, GetTerrainHeight(x, z), z, 0, 0, 0) then
                placed = placed + 1
            end
        end
    end
    return placed, wanted
end

function OnStart(self)
    local army = 'ARMY_1'
    local start = ScenarioUtils.MarkerToPosition(army)
    local placed, wanted = Place(army, LAND, {start[1] + 15, 0, start[3] - 40}, 10, false)
    LOG(string.format('OpenSupCom proving ground: ground %d of %d placed beside %s', placed, wanted, army))
    placed, wanted = Place(army, AIR, {start[1] + 15, 0, start[3] + 15}, 12, false)
    LOG(string.format('OpenSupCom proving ground: air %d of %d placed beside %s', placed, wanted, army))
    local water = FindWater(start)
    if water then
        placed, wanted = Place(army, NAVY, water, 4, true)
        LOG(string.format('OpenSupCom proving ground: fleet %d of %d placed at %.0f,%.0f', placed, wanted, water[1], water[3]))
    else
        LOG('OpenSupCom proving ground: no water within 400 m of ' .. army)
    end
    ForkThread(KeepStoresFull)
end

-- GiveResource only fills storage, so refill it as the armies spend.
function KeepStoresFull()
    while true do
        for _, name in {'ARMY_1', 'ARMY_2'} do
            local brain = GetArmyBrain(name)
            brain:GiveResource('MASS', 1000000)
            brain:GiveResource('ENERGY', 1000000)
        end
        WaitSeconds(TOP_UP_SECONDS) -- timer: pace
    end
end
