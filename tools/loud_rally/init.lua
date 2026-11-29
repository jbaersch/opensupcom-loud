-- Load the player's installed LOUD and give the generated local overlay priority.
local overlayRoot = InitFileDir
InitFileDir = fa_path .. '/LOUD/bin'
dofile(InitFileDir .. '/LoudDataPath.lua')
InitFileDir = overlayRoot
table.insert(path, 1, { dir = overlayRoot .. '/overlay', mountpoint = '/' })
