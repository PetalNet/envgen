#pragma once

#include "Components/ActorComponent.h"
#include "CoreMinimal.h"
#include "EnvGenTracks.generated.h"

class UMaterialParameterCollection;
class UTexture2D;
class UTextureRenderTarget2D;

/** What left a mark. */
UENUM(BlueprintType)
enum class EEnvGenPress : uint8
{
	Foot,
	Tyre,
	Round
};

/**
 * Bare earth that gives under weight. Whatever walks, rolls or comes to rest near the viewer presses a mark into a
 * height map that travels with the viewer, and the ground material sinks by it: a few millimetres into dry dirt,
 * several centimetres into mud, with a lip pushed up round it. Marks fill with water like any other hollow, keep their
 * shape as the mud dries, and wear away over MarkSeconds, faster in the rain.
 *
 * Characters, simulating bodies and wheeled skeletal meshes are followed by themselves. Anything else calls Press.
 */
UCLASS(ClassGroup = "EnvGen")
class ENVGEN_API UEnvGenTracks : public UActorComponent
{
	GENERATED_BODY()

public:
	UEnvGenTracks();

	/** The map of marks the ground material reads. Written by the level build. */
	UPROPERTY(EditAnywhere, Category = "Tracks")
	TObjectPtr<UTextureRenderTarget2D> Target;

	UPROPERTY(EditAnywhere, Category = "Tracks")
	TObjectPtr<UMaterialParameterCollection> Parameters;

	/** Seconds a mark lasts on dry ground. */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "Tracks", meta = (ClampMin = 1))
	float MarkSeconds = 1800;

	/** How soft bare earth is now, 0 baked to 1 deep mud. Set by the environment from how wet it is. */
	float Softness = 0;
	/** How hard it is raining, 0 to 1. */
	float Rain = 0;

	/** Presses a mark centred at a place: its heading, its length and width in cm, and its weight from 0 to 1. */
	UFUNCTION(BlueprintCallable, Category = "EnvGen")
	void Press(FVector Where, float YawDeg, FVector2D SizeCm, float Weight, EEnvGenPress Shape);

	/** Lays the footprints of a walk and, a little to its right, the rut of a wheel. For trying the ground out. */
	void Walk(FVector From, float YawDeg, float Metres);

	virtual void BeginPlay() override;
	virtual void TickComponent(float DeltaTime, ELevelTick TickType, FActorComponentTickFunction* ThisTickFunction) override;

	/** The side of the square of ground the map covers, in cm, and of the map, in pixels. */
	static constexpr float WindowCm = 3200;
	static constexpr int32 Pixels = 2048;

private:
	struct FMark
	{
		FVector2D At;
		FVector2D Size;
		float Yaw;
		float Weight;
		EEnvGenPress Shape;
	};
	struct FMover
	{
		FVector Last = FVector::ZeroVector;
		bool bLeft = false;
	};

	void Follow();
	void Draw(TArrayView<const FMark> New, bool bAfresh);

	UPROPERTY(Transient)
	TArray<TObjectPtr<UTexture2D>> Stamps;

	TArray<FMark> Marks;
	int32 Drawn = 0;
	TMap<TWeakObjectPtr<const UObject>, TMap<FName, FMover>> Movers;
	FVector2D Corner = FVector2D(1.0e9);
	float SinceFollow = 0;
	float SinceFresh = 0;
};
