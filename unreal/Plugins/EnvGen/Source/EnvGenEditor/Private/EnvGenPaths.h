#pragma once

#include "CoreMinimal.h"

/** Where this build writes its assets: /Game/EnvGen/Generated, or a tile's own folder in a map of many tiles. */
FString& EnvGenGeneratedPath();

/** A tile of a larger map is ground, plants and buildings only; the world level holds the sky and the records. */
bool& EnvGenTileOnly();
