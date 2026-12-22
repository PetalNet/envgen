#pragma once

#include "CoreMinimal.h"

/**
 * Builds the level that holds a map of many tiles: the sky, the records, the tile loader and one far stand-in
 * per tile. The tiles themselves were built before, each as its own level. Writes the build receipt.
 */
bool BuildEnvGenWorld(const FString& WorldManifestPath, FString& Error);
