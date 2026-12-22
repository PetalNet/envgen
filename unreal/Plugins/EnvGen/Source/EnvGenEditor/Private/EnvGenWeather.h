#pragma once

#include "CoreMinimal.h"

class UMaterialParameterCollection;
class UPackage;

/** The one collection every generated material reads the weather from, shared by all tiles of a project. */
UMaterialParameterCollection* EnvGenConditionsCollection();

/** Make every lit surface material in these packages darken and gloss when wet and whiten under snow. */
void EnvGenApplyWeather(const TArray<UPackage*>& Packages);
