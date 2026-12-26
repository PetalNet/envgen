#pragma once

#include "CoreMinimal.h"

class UPackage;
class UWorld;

/** What the dry-land build put in the level, for the receipt. */
struct FEnvGenDrylandCount
{
	int32 Meshes = 0, Instances = 0, Solid = 0;
};

/**
 * Stand the plants and stones of dry land where the pipeline put them (envgen/dryland.py). The manifest's `dryland`
 * block names each mesh and its rows in one table of instances; nothing is placed or scaled here. A manifest without
 * the block adds nothing and succeeds. `Earth` is the ground's own colour, which dusts the stones lying on it.
 */
bool EnvGenAddDryland(UWorld* World, const FString& ManifestPath, const FString& MaterialsDirectory, const FLinearColor& Earth,
	TArray<UPackage*>& Packages, FEnvGenDrylandCount& Count, FString& Error);

/**
 * The real land past the surround (envgen/horizon.py), out to where the air hides it. `LowestCm` is lowered to the
 * lowest point of it, for the flat plane that closes the horizon behind. Nothing is added without a `horizon` block.
 */
bool EnvGenAddFarHills(UWorld* World, const FString& ManifestPath, TArray<UPackage*>& Packages, double& LowestCm, FString& Error);
