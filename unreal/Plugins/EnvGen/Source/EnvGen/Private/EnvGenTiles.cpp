#include "EnvGenTiles.h"

#include "Engine/LevelStreamingDynamic.h"
#include "Engine/World.h"
#include "GameFramework/PlayerController.h"

AEnvGenTiles::AEnvGenTiles()
{
	PrimaryActorTick.bCanEverTick = true;
	PrimaryActorTick.bStartWithTickEnabled = true;
}

void AEnvGenTiles::AddViewer(AActor* Viewer)
{
	if (Viewer)
	{
		Viewers.AddUnique(Viewer);
	}
}

void AEnvGenTiles::RemoveViewer(AActor* Viewer)
{
	Viewers.Remove(Viewer);
}

double AEnvGenTiles::DistanceToTile(const FEnvGenTile& Tile, const FVector& Location) const
{
	const double Half = TileSizeCm / 2;
	const double X = FMath::Max(FMath::Abs(Location.X - Tile.OffsetCm.X) - Half, 0.0);
	const double Y = FMath::Max(FMath::Abs(Location.Y - Tile.OffsetCm.Y) - Half, 0.0);
	return FMath::Sqrt(X * X + Y * Y);
}

TArray<int32> AEnvGenTiles::TilesNear(const FVector& Location, double DistanceCm) const
{
	TArray<int32> Near;
	for (int32 Index = 0; Index < Tiles.Num(); ++Index)
	{
		if (DistanceToTile(Tiles[Index], Location) <= DistanceCm)
		{
			Near.Add(Index);
		}
	}
	return Near;
}

bool AEnvGenTiles::IsLoadedAt(FVector Location) const
{
	for (int32 Index = 0; Index < Tiles.Num() && Index < Streaming.Num(); ++Index)
	{
		if (DistanceToTile(Tiles[Index], Location) <= 0 && Streaming[Index] && Streaming[Index]->IsLevelVisible())
		{
			return true;
		}
	}
	return false;
}

void AEnvGenTiles::BeginPlay()
{
	Super::BeginPlay();
	Streaming.SetNum(Tiles.Num());
	Update();
}

void AEnvGenTiles::Tick(float DeltaSeconds)
{
	Super::Tick(DeltaSeconds);
	SinceUpdate += DeltaSeconds;
	if (SinceUpdate >= 0.25f)
	{
		SinceUpdate = 0;
		Update();
	}
}

void AEnvGenTiles::Update()
{
	UWorld* World = GetWorld();
	if (!World || Streaming.Num() != Tiles.Num())
	{
		return;
	}
	TArray<FVector> Points;
	for (FConstPlayerControllerIterator It = World->GetPlayerControllerIterator(); It; ++It)
	{
		if (const APlayerController* Player = It->Get())
		{
			FVector Location;
			FRotator Rotation;
			Player->GetPlayerViewPoint(Location, Rotation);
			Points.Add(Location);
		}
	}
	for (int32 Index = Viewers.Num() - 1; Index >= 0; --Index)
	{
		if (const AActor* Viewer = Viewers[Index].Get())
		{
			Points.Add(Viewer->GetActorLocation());
		}
		else
		{
			Viewers.RemoveAtSwap(Index);
		}
	}
	for (int32 Index = 0; Index < Tiles.Num(); ++Index)
	{
		const FEnvGenTile& Tile = Tiles[Index];
		double Nearest = TNumericLimits<double>::Max();
		for (const FVector& Point : Points)
		{
			Nearest = FMath::Min(Nearest, DistanceToTile(Tile, Point));
		}
		ULevelStreamingDynamic* Level = Streaming[Index];
		const bool bHeld = Level && Level->ShouldBeLoaded();
		const bool bWanted = Nearest <= (bHeld ? UnloadDistanceCm : LoadDistanceCm);
		if (bWanted && !Level)
		{
			bool bStarted = false;
			Level = ULevelStreamingDynamic::LoadLevelInstanceBySoftObjectPtr(
				World, Tile.Level, FTransform(Tile.OffsetCm), bStarted, FString::Printf(TEXT("EnvGenTile_%s"), *Tile.Id));
			Streaming[Index] = Level;
		}
		else if (Level && bWanted != bHeld)
		{
			Level->SetShouldBeLoaded(bWanted);
			Level->SetShouldBeVisible(bWanted);
		}
		// The stand-in stays until the tile itself is on screen, so the ground never blinks out.
		if (Tile.Proxy)
		{
			const bool bShown = Level && Level->IsLevelVisible();
			Tile.Proxy->SetActorHiddenInGame(bShown);
			Tile.Proxy->SetActorEnableCollision(!bShown);
		}
	}
}
