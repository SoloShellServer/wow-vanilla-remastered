// cmproxy.dll, 2026-10-27 ([log] memory = 3, research): what the map from the files holds (mapterrain.cpp) - the bytes of
// its GPU copies by kind (under DXVK each costs its size in the game's 32-bit address space, whatever the pool), what
// its buildings keep in memory beside them, and how many tiles, buildings and leaf textures that is.
#pragma once

struct MapMemory
{
    unsigned long long ground = 0, doodads = 0, buildings = 0, leafTex = 0, kept = 0;
    unsigned fullTiles = 0, groundTiles = 0, pending = 0, buildingModels = 0, textures = 0;
};
void MapTerrainMemory(MapMemory& m);   // on the render thread, as MapTerrainUpdate
