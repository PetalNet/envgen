#pragma once

#include "CoreMinimal.h"

class UMaterialInterface;
class UMaterialParameterCollection;
class UPackage;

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
