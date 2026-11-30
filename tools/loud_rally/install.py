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
# army owns a tier 3 land factory its tier 1 bots and tanks stop: the factories
# that can make better units are not left to the old ones' output.
BUILDERS_SHA256 = "ae6f9603a5a10e3da095cba1fb089bba73445f11ea7d007fd83329b824750f5b"
BUILDERS_INSERT_BEFORE = {
    137: """
            { UCBC, 'HaveLessThanUnitsWithCategory', { 1, FACTORY * LAND * TECH3 }},
""",
    156: """
            { UCBC, 'HaveLessThanUnitsWithCategory', { 1, FACTORY * LAND * TECH3 }},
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
    source = Path(__file__).resolve().parent
    layer = output / "overlay/lua"
    write_file(layer / "platoon.lua", platoon)
    write_file(layer / "AI/AIBuilders/Loud_AI_Factory_Land_Builders.lua", builders)
    write_file(layer / "opensupcom_loud_rally.lua", (source / "rally.lua").read_bytes())
    write_file(output / "init.lua", (source / "init.lua").read_bytes())


if __name__ == "__main__":
    main()
