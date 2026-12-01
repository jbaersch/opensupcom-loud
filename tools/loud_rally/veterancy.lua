-- What each veterancy level adds, on top of LOUD's own regen and vision buffs.
-- The sim loads it from the end of buffdefinitions.lua, the unit panel
-- from unitview.lua; both patched by install.py.

local HEALTH = 0.10 -- per level, of the blueprint's maximum health
local DAMAGE = 0.08 -- per level, of each weapon's damage
local FIRE   = 0.03 -- per level, of each weapon's rate of fire

local function Percent(value)
    return math.floor(value * 100 + 0.5)
end

-- The UI state loads this file too, for the panel, and has no buff globals.
if rawget(_G, 'BuffBlueprint') then
    for level = 1, 5 do
        -- LOUD's own health buff grows 4% a level: the same buff, a bigger step.
        Buffs['VeterancyHealth' .. level].Affects.MaxHealth.Mult = 1 + HEALTH * level
        BuffBlueprint { Name = 'VeterancyDamage' .. level,
            BuffType = 'VET_DAMAGE',
            Stacks = 'REPLACE',
            Duration = -1,
            Affects = { Damage = { Add = 0, Mult = 1 + DAMAGE * level } },
        }
        -- A rate of fire buff scales the delay between shots, so it shrinks.
        BuffBlueprint { Name = 'VeterancyRateOfFire' .. level,
            BuffType = 'VET_RATEOFFIRE',
            Stacks = 'REPLACE',
            Duration = -1,
            Affects = { RateOfFire = { Add = 0, Mult = 1 / (1 + FIRE * level) } },
        }
    end
end

-- LOUD's rate of fire buff divides by every weapon's rate of fire; a death
-- weapon has none, which would stop the level from being applied.
function Prepare(unit)
    for i = 1, unit:GetWeaponCount() do
        local bp = unit:GetWeapon(i).bp
        if not bp.RateOfFire then
            bp.RateOfFire = 1
        end
    end
end

-- The veterancy level a unit's kills have reached, by the blueprint's thresholds.
function Level(bp, kills)
    local thresholds = bp.Veteran or import('/lua/game.lua').VeteranDefault
    local level = 0
    for i = 1, 5 do
        if thresholds['Level' .. i] and kills >= thresholds['Level' .. i] then
            level = i
        end
    end
    return level
end

-- The unit panel's view of a blueprint: its abilities, with a last line for
-- what the unit's veterancy level adds.
function ShownBlueprint(bp, info)
    local level = info.kills and bp.Veteran and Level(bp, info.kills) or 0
    if level == 0 then
        return bp
    end
    local abilities = {}
    for _, ability in bp.Display.Abilities or {} do
        table.insert(abilities, ability)
    end
    table.insert(abilities, string.format('Veteran %d: +%d%% health, +%d%% damage, +%d%% fire rate',
        level, Percent(HEALTH * level), Percent(DAMAGE * level), Percent(FIRE * level)))
    return setmetatable({ Display = setmetatable({ Abilities = abilities }, { __index = bp.Display }) },
                        { __index = bp })
end
