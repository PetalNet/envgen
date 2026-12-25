#pragma once

#include "CoreMinimal.h"

class UMaterialInterface;
class UMaterialParameterCollection;
class UPackage;
class UWorld;

/** The one collection every generated material reads the weather from, shared by all tiles of a project. */
UMaterialParameterCollection* EnvGenConditionsCollection();

/** Make every lit surface material in these packages darken and gloss when wet and whiten under snow. */
void EnvGenApplyWeather(const TArray<UPackage*>& Packages);

/**
 * A broadleaf tree's leaf material that follows the year: leaves turn in autumn, fall, and come back in spring.
 * A copy of the engine's own material, shared by all tiles of a project; the engine's asset is not changed.
 * Returns the material given where it cannot be copied.
 */
UMaterialInterface* EnvGenSeasonalLeaf(UMaterialInterface* Leaf);

/**
 * Put falling rain and snow in the level: one mesh of streaks and flakes that keeps itself round whoever is looking,
 * falls and drifts with the wind, and is as dense as the Rainfall and Snowfall scalars say. Nothing shows at zero.
 */
void EnvGenAddPrecipitation(UWorld* World);

/** The name of the node in a material that says how far, in cm, each place lies below the brim of the hollow it is in. */
inline const TCHAR* EnvGenLowDesc() { return TEXT("EnvGenLow"); }

/** The map that marks in the earth are drawn into, one for a project, saved with its shared content. */
class UTextureRenderTarget2D* EnvGenTracksMap();
