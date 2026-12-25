#pragma once

#include "CoreMinimal.h"

class AActor;
class ALandscape;
class FJsonObject;
class UMaterialInterface;
class UPackage;
class UWorld;

/** A tree beyond the tile: placed by the pipeline, foot height included, as the surround's ground is coarser. */
struct FEnvGenContextTree
{
	FVector FootCm;
	double HeightM = 0, CrownRadiusM = 0, YawDeg = 0;
	bool bConifer = false;
};

struct FEnvGenContextState
{
	TArray<FEnvGenContextTree> Trees;
	bool bPresent = false;
	TArray<AActor*> Actors;
	TArray<FVector> GroundProbesCm;
	TSharedPtr<FJsonObject> Counts;
	UMaterialInterface* Material = nullptr;
	double WorstUvErrorCm = 0;
};

bool BuildEnvGenContext(UWorld* World, const FString& ManifestPath, UMaterialInterface* Material, TArray<UPackage*>& Packages,
	FEnvGenContextState& State, FString& Error);

bool FinishEnvGenContext(ALandscape* ContextLandscape, const FEnvGenContextState& State,
	TSharedRef<FJsonObject> Receipt, FString& Error);
