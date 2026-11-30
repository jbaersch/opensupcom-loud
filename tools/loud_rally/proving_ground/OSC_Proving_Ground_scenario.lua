version = 3 -- Lua Version. Dont touch this
ScenarioInfo = {
    name = "OSC Proving Ground",
    description = "Coastal Conflict for two, with squads beside the first start: a ground squad, an air squad and a fleet, full stores. For trying orders and formations out.",
    preview = '',
    map_version = '1.1',
    type = 'skirmish',
    starts = true,
    size = {2048, 1024},
    map = '/maps/Coastal conflict/Coastal conflict.scmap',
    save = '/maps/Coastal conflict/Coastal conflict_save.lua',
    script = '/maps/OSC Proving Ground/OSC_Proving_Ground_script.lua',
    norushradius = 0,
    Configurations = {
        ['standard'] = {
            teams = {
                {
                    name = 'FFA',
                    armies = {'ARMY_1', 'ARMY_2'}
                },
            },
            customprops = {
            },
        },
    },
}
