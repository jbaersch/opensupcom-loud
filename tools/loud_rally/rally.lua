local markers = import('/lua/ai/aiutilities.lua').AIGetMarkerLocations

-- LandForce's waypoint arrival, merge range and local target scan.
local arrivalRadius = 35
local assemblyRadius = 85
local enemyBuffer = 90 + assemblyRadius
local retryLimit = 6
local reinforcementWait = 240
local reassessInterval = 41
-- A stock five-try transport request took about 480 ticks in the same plan.
local regroupWindow = retryLimit * 480

local function expired(state)
    return state.expires and GetGameTick() >= state.expires
end

local function distance(a, b)
    return VDist2(a[1], a[3], b[1], b[3])
end

-- Said once per army and layer, so a game's log shows whether the rally ran.
local function said(brain, layer, enabled, why)
    brain.OpenSupComLoudRallySaid = brain.OpenSupComLoudRallySaid or {}
    if brain.OpenSupComLoudRallySaid[layer] == nil then
        brain.OpenSupComLoudRallySaid[layer] = enabled
        LOG(string.format('OpenSupCom LOUD rally: %s %s on %s (%s)', brain.Nickname or brain.ArmyIndex,
            enabled and 'enabled' or 'disabled', layer, why))
    end
    return enabled
end

function Enabled(brain, layer)
    if brain.BrainType ~= 'AI' then
        return false
    end
    if layer ~= 'Land' then
        return said(brain, layer, false, 'not a land platoon')
    end
    for _, opponent in ipairs(ArmyBrains) do
        if opponent.BrainType == 'Human' and IsEnemy(brain.ArmyIndex, opponent.ArmyIndex) then
            return said(brain, layer, true, 'a human enemy')
        end
    end
    return said(brain, layer, false, 'no human enemy')
end

function Start(platoon)
    local state = { attempts = 0 }
    platoon.OpenSupComLoudRallyState = state
    return state
end

function AdoptAfterMerge(recipient, previous)
    local state = recipient.OpenSupComLoudRallyState
    if not state then return end
    if not state.at and not state.expires and previous and previous.at and previous.move
            and previous.expires and not expired(previous) then
        state.at = previous.at
        state.attempts = previous.attempts
        state.expires = previous.expires
        state.from = previous.move
    end
    if state.at then
        state.rosterChanged = true
        state.assemblyLogged = false
    end
end

local function route(platoon, brain, origin, at, threat)
    if brain:GetThreatAtPosition(at, ScenarioInfo.IMAPBlocks, true, 'AntiSurface') > threat then
        return false
    end
    local slowest
    for _, unit in ipairs(platoon:GetPlatoonUnits()) do
        if not unit.Dead then
            if not unit:CanPathTo(at) then
                return false
            end
            local speed = unit:GetBlueprint().Physics.MaxSpeed
            if speed and speed > 0 then
                slowest = slowest and math.min(slowest, speed) or speed
            end
        end
    end
    if not slowest then
        return false
    end
    local path, _, length = platoon.PlatoonGenerateSafePathToLOUD(
        brain, platoon, 'Land', origin, at, threat, 160)
    return path, (length or distance(origin, at)) / slowest
end

local function choose(platoon, brain, origin, enemy, threat)
    local choices = {}
    local function add(point, preferred)
        local at = point.Position
        if distance(origin, at) <= arrivalRadius then
            return
        end
        local separation = enemy and distance(at, enemy)
        if separation and (separation < enemyBuffer
                or separation + arrivalRadius >= distance(origin, enemy)) then
            return
        end
        table.insert(choices, {
            at = at,
            rank = preferred and 0 or 1,
            cost = separation or distance(origin, at),
        })
    end

    local plan = brain.AttackPlan
    if enemy and plan and not plan.Pending and plan.StagePoints then
        for i = 1, plan.StageCount or 0 do
            local point = plan.StagePoints[i]
            if point and point.Type == 'Land' and point.Position then
                add(point, true)
            end
        end
    end
    local kind = enemy and 'Land Path Node' or 'Defensive Point'
    for _, point in ipairs(markers(kind)) do
        add(point, false)
    end
    table.sort(choices, function(a, b)
        if a.rank ~= b.rank then return a.rank < b.rank end
        if a.cost ~= b.cost then return a.cost < b.cost end
        if a.at[1] ~= b.at[1] then return a.at[1] < b.at[1] end
        return a.at[3] < b.at[3]
    end)

    for _, point in ipairs(choices) do
        local path, time = route(platoon, brain, origin, point.at, threat)
        if path then
            return point.at, path, time
        end
    end
end

local function assembled(platoon, at)
    local near, total = 0, 0
    for _, unit in ipairs(platoon:GetPlatoonUnits()) do
        if not unit.Dead then
            total = total + 1
            if distance(unit:GetPosition(), at) <= assemblyRadius then
                near = near + 1
            end
        end
    end
    return near, total
end

local function atStage(platoon, at, near, total)
    if total == 0 or near ~= total then
        return false
    end
    local center = platoon:GetPlatoonPosition()
    return center and distance(center, at) <= arrivalRadius
end

local function moveTag(platoon, brain, state)
    if not state.move then
        state.move = string.format('%d/%s/%s/%d', brain.ArmyIndex,
            tostring(platoon.BuilderName), tostring(platoon.BuilderInstance), GetGameTick())
        if state.from then
            LOG(string.format('OpenSupCom LOUD rally: %s inherited rally=%s from=%s',
                brain.Nickname, state.move, state.from))
        end
    end
    return state.move
end

local function logAssembly(platoon, brain, state, near, total)
    if state.assemblyLogged then return end
    local tag = moveTag(platoon, brain, state)
    LOG(string.format('OpenSupCom LOUD rally: %s assembled %d/%d at %.1f %.1f rally=%s',
        brain.Nickname, near, total, state.at[1], state.at[3], tag))
    state.assemblyLogged = true
    state.waitSince = state.waitSince or GetGameTick()
end

function Ready(platoon, brain, origin, threat, state)
    if not state.at or expired(state) then return false end
    if state.rosterChanged then
        state.rosterChanged = false
        if not route(platoon, brain, origin, state.at, threat) then
            state.at, state.move, state.waitSince = false, false, false
            return false
        end
        if expired(state) or not brain:PlatoonExists(platoon) then return false end
    end
    local near, total = assembled(platoon, state.at)
    if not atStage(platoon, state.at, near, total) then return false end
    logAssembly(platoon, brain, state, near, total)
    return true
end

function CanDepart(platoon, state)
    if not state.at or expired(state) then return false end
    local near, total = assembled(platoon, state.at)
    return atStage(platoon, state.at, near, total)
end

--- Holds the original LandForce plan so its next iteration can merge nearby
--- platoons and apply the normal target score with their combined strength.
function Regroup(platoon, brain, origin, enemy, threat, formation, state)
    if expired(state) then return false end
    if Ready(platoon, brain, origin, threat, state) then
        if GetGameTick() - state.waitSince >= regroupWindow then
            return false
        end
        WaitTicks(reassessInterval)
        return true
    end
    if state.attempts >= retryLimit then
        return false
    end
    local at, path, time = state.at
    if at then
        path, time = route(platoon, brain, origin, at, threat)
        if not path then
            at = false
        end
    end
    if not at then
        at, path, time = choose(platoon, brain, origin, enemy, threat)
        state.at = at
        state.waitSince = false
        state.move = false
        state.assemblyLogged = false
    end
    if expired(state) or not brain:PlatoonExists(platoon) then return false end
    state.attempts = state.attempts + 1
    if path then
        local early, count = assembled(platoon, at)
        local tag = moveTag(platoon, brain, state)
        LOG(string.format('OpenSupCom LOUD rally: %s moves %d units to %.1f %.1f rally=%s',
            brain.Nickname, count, at[1], at[3], tag))
        platoon.MoveThread = platoon:ForkThread(platoon.MovePlatoon, path, formation, false, 12)
        local deadline = GetGameTick() + math.ceil(time * 20) + reinforcementWait
        state.expires = state.expires or deadline + regroupWindow
        deadline = math.min(deadline, state.expires)
        local near, total = early, count
        while brain:PlatoonExists(platoon) and not atStage(platoon, at, near, total)
                and GetGameTick() < deadline do
            WaitTicks(21)
            near, total = assembled(platoon, at)
        end
        if not expired(state) and brain:PlatoonExists(platoon) then
            local complete = atStage(platoon, at, near, total)
            if complete then
                logAssembly(platoon, brain, state, near, total)
            else
                LOG(string.format('OpenSupCom LOUD rally: %s gathered %d/%d at %.1f %.1f rally=%s',
                    brain.Nickname, near, total, at[1], at[3], tag))
            end
        end
        WaitTicks(reassessInterval)
        return true
    end
    WaitTicks(reinforcementWait)
    return true
end
