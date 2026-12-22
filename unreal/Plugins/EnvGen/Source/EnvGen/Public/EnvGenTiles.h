#pragma once

#include "CoreMinimal.h"
#include "GameFramework/Info.h"
#include "EnvGenTiles.generated.h"

class ULevelStreamingDynamic;

/** One tile of a map that is larger than a single tile. */
USTRUCT(BlueprintType)
struct FEnvGenTile
{
	GENERATED_BODY()

	UPROPERTY(VisibleAnywhere, BlueprintReadOnly, Category = "EnvGen")
	FString Id;

	/** The tile's own level, built around its own centre. */
	UPROPERTY(VisibleAnywhere, BlueprintReadOnly, Category = "EnvGen")
	TSoftObjectPtr<UWorld> Level;

	/** Where the tile's centre is in the world, in centimetres. */
	UPROPERTY(VisibleAnywhere, BlueprintReadOnly, Category = "EnvGen")
	FVector OffsetCm = FVector::ZeroVector;

	/** The coarse stand-in that is shown while the tile is not loaded. */
	UPROPERTY(VisibleAnywhere, BlueprintReadOnly, Category = "EnvGen")
	TObjectPtr<AActor> Proxy;
};

/**
 * Loads the tiles near every viewer and shows a far stand-in for the rest.
 *
 * Viewers are the players' cameras and any actor registered with AddViewer, so a vehicle or a sensor that
 * no player is looking through still has ground under it.
 */
UCLASS()
class ENVGEN_API AEnvGenTiles : public AInfo
{
	GENERATED_BODY()

public:
	AEnvGenTiles();

	UPROPERTY(VisibleAnywhere, BlueprintReadOnly, Category = "EnvGen")
	TArray<FEnvGenTile> Tiles;

	UPROPERTY(VisibleAnywhere, BlueprintReadOnly, Category = "EnvGen")
	double TileSizeCm = 100800;

	/** A tile is loaded when a viewer comes within this distance of its edge. */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "EnvGen")
	double LoadDistanceCm = 60000;

	/** A loaded tile is let go when every viewer is further than this from its edge. */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "EnvGen")
	double UnloadDistanceCm = 90000;

	/** Any actor that needs the full tile around it: a vehicle, a robot, a camera. */
	UFUNCTION(BlueprintCallable, Category = "EnvGen")
	void AddViewer(AActor* Viewer);

	UFUNCTION(BlueprintCallable, Category = "EnvGen")
	void RemoveViewer(AActor* Viewer);

	/** Whether the full tile under this point is loaded and shown. */
	UFUNCTION(BlueprintPure, Category = "EnvGen")
	bool IsLoadedAt(FVector Location) const;

	/** The tiles a viewer at this point needs, by index. */
	TArray<int32> TilesNear(const FVector& Location, double DistanceCm) const;

	virtual void BeginPlay() override;
	virtual void Tick(float DeltaSeconds) override;

private:
	void Update();
	double DistanceToTile(const FEnvGenTile& Tile, const FVector& Location) const;

	UPROPERTY(Transient)
	TArray<TObjectPtr<ULevelStreamingDynamic>> Streaming;

	UPROPERTY(Transient)
	TArray<TWeakObjectPtr<AActor>> Viewers;

	float SinceUpdate = 0;
};
