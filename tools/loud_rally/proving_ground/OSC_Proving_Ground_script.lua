-- One of every ground and air unit beside the first army's start, in rows by
-- blueprint id, and full stores of resources for both armies, refilled every few seconds.
local ScenarioUtils = import('/lua/sim/ScenarioUtilities.lua')

local COLUMNS = 16
local SPACING = 4
local TOP_UP_SECONDS = 5

function OnPopulate()
    ScenarioUtils.InitializeArmies()
end

function OnStart(self)
    local army = 'ARMY_1'
    local start = ScenarioUtils.MarkerToPosition(army)
    local ids = EntityCategoryGetUnitList(categories.MOBILE * (categories.LAND + categories.AIR)
        - categories.NAVAL - categories.COMMAND - categories.INSIGNIFICANTUNIT)
    table.sort(ids)
    local placed = 0
    for _, id in ids do
        local column = math.mod(placed, COLUMNS)
        local row = math.floor(placed / COLUMNS)
        local x = start[1] + 12 + column * SPACING
        local z = start[3] + 12 + row * SPACING
        if CreateUnitHPR(id, army, x, GetTerrainHeight(x, z), z, 0, 0, 0) then
            placed = placed + 1
        end
    end
    LOG(string.format('OpenSupCom proving ground: %d of %d units placed beside %s', placed, table.getn(ids), army))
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
