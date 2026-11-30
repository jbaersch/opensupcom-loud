"""Build the local LOUD rendezvous overlay from the player's installation."""

import argparse
import hashlib
from pathlib import Path
from tempfile import NamedTemporaryFile
from zipfile import ZipFile


# LOUD 8.25, /lua/platoon.lua. Pin exact bytes so offsets never silently
# patch a different plan after LOUD is updated. The source stays outside Git.
PLATOON_SHA256 = "7b9b3294e7a29ab58d9cdf9dd58eac4f7ee4c2ea50553ee61c7cc29c856e3279"
INSERT_BEFORE = {
    9066: """
        local rally = false
        if ScenarioInfo.Options.OpenSupComLoudAIStaging then
            local helper = import('/lua/opensupcom_loud_rally.lua')
            if helper.Enabled(aiBrain, MovementLayer) then
                rally = helper
                local originalMerge = MergeWithNearbyPlatoons
                MergeWithNearbyPlatoons = function(group, brain, plan, radius, requireMatch, limit)
                    local wasUsingTransport = group.UsingTransport
                    local merged = originalMerge(group, brain, plan, radius, requireMatch, limit)
                    -- The empty-neighbor return leaves the merge's transport guard set.
                    if not wasUsingTransport and not merged then
                        group.UsingTransport = false
                    end
                    return merged
                end
            end
        end
        local rallyState = rally and rally.Start(self)
        local rallyEnemy, rallyScore, attackFromRally
""",
    9083: """
            rallyEnemy, rallyScore, attackFromRally = false, -1, false
""",
    9133: """
                    if rally then
                        platPos = GetPlatoonPosition(self) or platPos
                    end
""",
    9225: """
                    if rally and value > rallyScore
                        and not Behaviors.LocationInWaterCheck(targetLocation) then
                        rallyEnemy, rallyScore = LOUDCOPY(targetLocation), value
                    end
""",
    9300: """
            if rally and target then
                if targettype == 'HiPri' then
                    targetLocation = LOUDCOPY(target.Position)
                    targetclass = target.Type
                    if rallyState.at or rallyState.expires then
                        local threat = CalculatePlatoonThreat(self, 'Surface', ALLUNITS)
                        if rally.Ready(self, aiBrain, platPos, threat, rallyState) then
                            attackFromRally = rallyState.move
                        else
                            if not rally.Regroup(self, aiBrain, platPos, targetLocation,
                                    threat, PlatoonFormation, rallyState) then
                                self.OpenSupComLoudRallyState = nil
                                return self:SetAIPlan('ReturnToBaseAI', aiBrain)
                            end
                            continue
                        end
                    end
                end
            end
""",
    9307: """
                if rally then
                    local threat = CalculatePlatoonThreat(self, 'Surface', ALLUNITS)
                    if not rally.Regroup(self, aiBrain, platPos, rallyEnemy,
                            threat, PlatoonFormation, rallyState) then
                        self.OpenSupComLoudRallyState = nil
                        return self:SetAIPlan('ReturnToBaseAI', aiBrain)
                    end
                    continue
                end
""",
    9347: """
                if attackFromRally and not rally.CanDepart(self, rallyState) then
                    continue
                end
""",
    9369: """
                if rally and usedTransports then
                    rallyState = rally.Start(self)
                    notargetcount = 0
                end
""",
    9387: """
                        if attackFromRally and not rally.CanDepart(self, rallyState) then
                            continue
                        end
""",
    9391: """
                        if rally then
                            rallyState = rally.Start(self)
                            notargetcount = 0
                        end
                        if attackFromRally then
                            LOG(string.format('OpenSupCom LOUD rally: %s attacks with %d units at tick %d rally=%s',
                                aiBrain.Nickname, table.getn(GetPlatoonUnits(self)), GetGameTick(),
                                attackFromRally))
                        end
""",
    10214: """
                local rallyMerge, donorRally
                if planName == 'LandForceAILOUD' and self.PlanName == planName
                    and self.OpenSupComLoudRallyState then
                    rallyMerge = import('/lua/opensupcom_loud_rally.lua')
                    donorRally = aPlat.OpenSupComLoudRallyState
                end
""",
    10216: """
                if rallyMerge then
                    for _, unit in validUnits do
                        if not unit.Dead and unit.PlatoonHandle == self then
                            rallyMerge.AdoptAfterMerge(self, donorRally)
                            break
                        end
                    end
                end
""",
}

# LOUD 8.25, /lua/AI/AIBuilders/Loud_AI_Factory_Land_Builders.lua. Once the
# base has a tier 3 land factory its tier 1 bots and tanks stop there: the base's
# better units are not left to the old ones' output.
BUILDERS_SHA256 = "ae6f9603a5a10e3da095cba1fb089bba73445f11ea7d007fd83329b824750f5b"
BUILDERS_INSERT_BEFORE = {
    137: """
            { UCBC, 'FactoryLessAtLocation', { 'LocationType', 1, LANDT3 }},
""",
    156: """
            { UCBC, 'FactoryLessAtLocation', { 'LocationType', 1, LANDT3 }},
""",
}

# LOUD 8.25, /lua/sim/buffdefinitions.lua, /lua/sim/Unit.lua and
# /lua/ui/game/unitview.lua. A veterancy level adds more health, and damage
# and rate of fire; the unit panel lists what the level adds.
BUFFS_SHA256 = "70d07d547f2d42fc6b47611a4f177c4e0ae26707b117cb0694f8f0d5ffe34ef4"
BUFFS_INSERT_BEFORE = {
    1530: """
import('/lua/opensupcom_loud_veterancy.lua')

""",
}
UNIT_SHA256 = "d92de7af5308ea1ed0198310463f7c53366856ea78797adc9274fd75775d0fb9"
UNIT_INSERT_BEFORE = {
    4769: """
        buffTypes = { 'Regen', 'Health', 'VisionRadius', 'Damage', 'RateOfFire' }
        import('/lua/opensupcom_loud_veterancy.lua').Prepare(self)
""",
}
UNITVIEW_SHA256 = "f352435266b99a1a84c1cdea9fd55329c5bf19d29f50b1442e7a24b5cec97cc3"
UNITVIEW_INSERT_BEFORE = {
    510: """
        bp = import('/lua/opensupcom_loud_veterancy.lua').ShownBlueprint(bp, info)

""",
}

# LOUD 8.25, /lua/loudutilities.lua. The air ratio gates which bomber
# platoons the AI forms; its value goes to the log, once per recalculation.
UTILITIES_SHA256 = "763081c66ab53c4c99979ff1d1dc066bc7e45224d3a1e077bb3f42b04dd1479a"
UTILITIES_INSERT_BEFORE = {
    5580: """
            LOG(string.format('OpenSupCom LOUD air: %s tick %d air ratio %.2f bias %.2f',
                aiBrain.Nickname, GetGameTick(), aiBrain.AirRatio, aiBrain.AirBias))

""",
}

# LOUD 8.25, /lua/keymap/defaultKeyMap.lua. The game speed keys sit on the
# numeric keypad, which a laptop lacks: the main row's minus and equals keys
# change it too, and Shift makes the larger step.
KEYMAP_SHA256 = "87d853d764059e2b581c3d98ad5b9552013e841798c3b6956a051b7f8e6d2e53"
KEYMAP_INSERT_BEFORE = {
    149: """    ['Minus']               = 'decrease_game_speed',
    ['Shift-Minus']         = 'decrease_game_speed_by_3',
    ['Equals']              = 'increase_game_speed',
    ['Shift-Equals']        = 'increase_game_speed_by_3',
""",
}


def insert_lines(source: bytes, sha256: str, inserts: dict[int, str], name: str) -> bytes:
    if hashlib.sha256(source).hexdigest() != sha256:
        raise ValueError(f"This LOUD installation uses a different {name}")
    chunks = source.splitlines(keepends=True)
    for line, extra in sorted(inserts.items(), reverse=True):
        newline = b"\r\n" if chunks[line - 1].endswith(b"\r\n") else b"\n"
        chunks.insert(line - 1, extra.encode().replace(b"\n", newline))
    return b"".join(chunks)


def patch_land_force(source: bytes) -> bytes:
    return insert_lines(source, PLATOON_SHA256, INSERT_BEFORE, "lua/platoon.lua")


def patch_land_builders(source: bytes) -> bytes:
    return insert_lines(source, BUILDERS_SHA256, BUILDERS_INSERT_BEFORE,
                        "lua/AI/AIBuilders/Loud_AI_Factory_Land_Builders.lua")


def patch_veterancy(buffs: bytes, unit: bytes, unitview: bytes) -> tuple[bytes, bytes, bytes]:
    return (insert_lines(buffs, BUFFS_SHA256, BUFFS_INSERT_BEFORE, "lua/sim/buffdefinitions.lua"),
            insert_lines(unit, UNIT_SHA256, UNIT_INSERT_BEFORE, "lua/sim/Unit.lua"),
            insert_lines(unitview, UNITVIEW_SHA256, UNITVIEW_INSERT_BEFORE,
                         "lua/ui/game/unitview.lua"))


def write_file(path: Path, data: bytes) -> None:
    path.parent.mkdir(parents=True, exist_ok=True)
    with NamedTemporaryFile(dir=path.parent, delete=False) as temporary:
        staged = Path(temporary.name)
        try:
            temporary.write(data)
            temporary.close()
            staged.replace(path)
        finally:
            staged.unlink(missing_ok=True)


def main() -> None:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--fa-path", required=True, type=Path)
    parser.add_argument("--output", required=True, type=Path)
    args = parser.parse_args()
    fa_path = args.fa_path.resolve()
    output = args.output.resolve()
    if output.is_relative_to(fa_path):
        parser.error("Choose an output directory outside the game installation")

    with ZipFile(fa_path / "LOUD/gamedata/lua.scd") as archive:
        platoon = patch_land_force(archive.read("lua/platoon.lua"))
        builders = patch_land_builders(
            archive.read("lua/AI/AIBuilders/Loud_AI_Factory_Land_Builders.lua"))
        utilities = insert_lines(archive.read("lua/loudutilities.lua"), UTILITIES_SHA256,
                                 UTILITIES_INSERT_BEFORE, "lua/loudutilities.lua")
        keymap = insert_lines(archive.read("lua/keymap/defaultKeyMap.lua"), KEYMAP_SHA256,
                              KEYMAP_INSERT_BEFORE, "lua/keymap/defaultKeyMap.lua")
        buffs, unit, unitview = patch_veterancy(
            archive.read("lua/sim/buffdefinitions.lua"), archive.read("lua/sim/Unit.lua"),
            archive.read("lua/ui/game/unitview.lua"))
    source = Path(__file__).resolve().parent
    layer = output / "overlay/lua"
    write_file(layer / "platoon.lua", platoon)
    write_file(layer / "AI/AIBuilders/Loud_AI_Factory_Land_Builders.lua", builders)
    write_file(layer / "loudutilities.lua", utilities)
    write_file(layer / "keymap/defaultKeyMap.lua", keymap)
    write_file(layer / "sim/buffdefinitions.lua", buffs)
    write_file(layer / "sim/Unit.lua", unit)
    write_file(layer / "ui/game/unitview.lua", unitview)
    write_file(layer / "opensupcom_loud_veterancy.lua", (source / "veterancy.lua").read_bytes())
    write_file(layer / "opensupcom_loud_rally.lua", (source / "rally.lua").read_bytes())
    ground = source / "proving_ground"
    for name in ("OSC_Proving_Ground_scenario.lua", "OSC_Proving_Ground_script.lua"):
        write_file(output / "overlay/maps/OSC Proving Ground" / name, (ground / name).read_bytes())
    write_file(output / "init.lua", (source / "init.lua").read_bytes())


if __name__ == "__main__":
    main()
