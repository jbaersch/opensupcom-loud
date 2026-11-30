version = 3 -- Lua Version. Dont touch this
ScenarioInfo = {
    name = "OSC Proving Ground",
    description = "The Pass 1v1 with one of every ground and air unit beside the first start, and plenty of resources. For trying orders and units out.",
    preview = '',
    map_version = '1.0',
    type = 'skirmish',
    starts = true,
    size = {512, 512},
    map = '/maps/The Pass/The Pass.scmap',
    save = '/maps/The Pass/The Pass 1v1_save.lua',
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
