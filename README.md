# Dynamic Attribute Framework

SKSE framework for Skyrim Special Edition. Create, rename, hide and
rework attributes, including Health, Magicka and Stamina, from JSON.

Three plugins:

- `Dynamic_Attribute_Writer` applies the configuration in game.
- `Dynamic_Attribute_Hud` draws the bars inside the native HUD and
  level-up menus.
- `Dynamic_Attribute_Framework` is the optional in-game editor. It
  needs SKSE Menu Framework. Writer and HUD do not.

Requires SKSE, Address Library and Actor Value Generator.

## Building

Each folder is a CMake project using vcpkg and CommonLibSSE-NG.
Configure with the presets in each folder, then build Release.

## License

GPL-3.0-or-later. See LICENSE. Built with CommonLibSSE-NG.
