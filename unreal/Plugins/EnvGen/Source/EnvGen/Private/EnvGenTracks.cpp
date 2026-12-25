#include "EnvGenTracks.h"

#include "CanvasTypes.h"
#include "Components/SkeletalMeshComponent.h"
#include "Engine/Canvas.h"
#include "Engine/OverlapResult.h"
#include "Engine/Texture2D.h"
#include "Engine/TextureRenderTarget2D.h"
#include "Engine/World.h"
#include "GameFramework/Character.h"
#include "GameFramework/CharacterMovementComponent.h"
#include "GameFramework/PlayerController.h"
#include "Kismet/KismetMaterialLibrary.h"
#include "Kismet/KismetRenderingLibrary.h"

namespace
{
	constexpr int32 MostMarks = 3000;
	// The map's rest value: 128 of 255.
	const FLinearColor Rest(128.f / 255, 128.f / 255, 128.f / 255, 1);

	/** Height pressed at a place in a mark, -1 to 1, for x along and y across it from -1 to 1; W: how much of it applies. */
	float Shape(EEnvGenPress Kind, float X, float Y, float& W)
	{
		const auto Smooth = [](float A, float B, float V) { return FMath::SmoothStep(A, B, V); };
		float Inside = 0;
		float Tread = 0;
		// The outer fifth of the stamp is the lip that is squeezed up.
		const float U = X * 1.25f;
		const float V = Y * 1.25f;
		if (Kind == EEnvGenPress::Foot)
		{
			// A sole: broad at the ball, narrow at the arch, a separate heel pressed deeper.
			const float Half = 0.62f + 0.34f * Smooth(-0.25f, 0.45f, U) + 0.16f * Smooth(-0.35f, -0.75f, U);
			const float End = FMath::Sqrt(FMath::Max(0.f, 1 - FMath::Pow(FMath::Abs(U), 5.f)));
			Inside = FMath::Abs(U) < 1 ? (Half * End - FMath::Abs(V)) * 1.0f : 1 - FMath::Abs(U) - 0.05f;
			Tread = 0.16f * FMath::Sin(U * 26) * FMath::Cos(V * 5) + (U < -0.32f ? -0.12f : 0.f) + (FMath::Abs(U + 0.28f) < 0.05f ? 0.3f : 0.f);
		}
		else if (Kind == EEnvGenPress::Tyre)
		{
			Inside = 1 - FMath::Abs(V);
			Tread = 0.22f * (FMath::Sin((U + FMath::Abs(V) * 0.7f) * 19) > 0.2f ? 1.f : 0.f);
		}
		else
		{
			Inside = 1 - FMath::Sqrt(U * U + V * V);
		}
		const float Floor = Smooth(0.0f, 0.13f, Inside);
		const float Lip = Smooth(-0.24f, -0.04f, Inside) * (1 - Smooth(-0.04f, 0.06f, Inside));
		W = Smooth(-0.25f, -0.10f, Inside);
		if (Kind == EEnvGenPress::Tyre)
		{
			// Segments run into one another, so their ends fade.
			W *= 1 - Smooth(0.6f, 1.0f, FMath::Abs(X));
		}
		return -Floor * (0.85f - Tread) + 0.30f * Lip;
	}
}

UEnvGenTracks::UEnvGenTracks()
{
	PrimaryComponentTick.bCanEverTick = true;
}

void UEnvGenTracks::BeginPlay()
{
	Super::BeginPlay();
	constexpr int32 Side = 128;
	for (const EEnvGenPress Kind : {EEnvGenPress::Foot, EEnvGenPress::Tyre, EEnvGenPress::Round})
	{
		UTexture2D* Stamp = UTexture2D::CreateTransient(Side, Side, PF_B8G8R8A8);
		Stamp->SRGB = false;
		Stamp->AddressX = Stamp->AddressY = TA_Clamp;
		FColor* Out = static_cast<FColor*>(Stamp->GetPlatformData()->Mips[0].BulkData.Lock(LOCK_READ_WRITE));
		for (int32 Row = 0; Row < Side; ++Row)
		{
			for (int32 Column = 0; Column < Side; ++Column)
			{
				float Applies = 0;
				const float Height = Shape(Kind, (Column + 0.5f) / Side * 2 - 1, (Row + 0.5f) / Side * 2 - 1, Applies);
				const uint8 Value = uint8(FMath::Clamp(FMath::RoundToInt(128 + 127 * Height), 0, 255));
				Out[Row * Side + Column] = FColor(Value, Value, Value, uint8(FMath::Clamp(FMath::RoundToInt(255 * Applies), 0, 255)));
			}
		}
		Stamp->GetPlatformData()->Mips[0].BulkData.Unlock();
		Stamp->UpdateResource();
		Stamps.Add(Stamp);
	}
}

void UEnvGenTracks::Press(FVector Where, float YawDeg, FVector2D SizeCm, float Weight, EEnvGenPress Shape)
{
	// Baked ground takes a scuff; mud takes the whole foot.
	const float Depth = FMath::Clamp(Weight, 0.f, 1.f) * FMath::Lerp(0.10f, 1.0f, FMath::Clamp(Softness, 0.f, 1.f));
	if (Marks.Num() >= MostMarks)
	{
		const int32 Gone = MostMarks / 10;
		Marks.RemoveAt(0, Gone);
		Drawn = FMath::Max(0, Drawn - Gone);
	}
	Marks.Add({FVector2D(Where), SizeCm * 1.25, YawDeg, Depth, Shape});
}

void UEnvGenTracks::Walk(FVector From, float YawDeg, float Metres)
{
	const FVector Along = FRotator(0, YawDeg, 0).Vector();
	const FVector Across(-Along.Y, Along.X, 0);
	const int32 Steps = FMath::Clamp(FMath::RoundToInt(Metres / 0.72f), 1, 200);
	for (int32 Step = 0; Step < Steps; ++Step)
	{
		const float Side = Step % 2 ? 1 : -1;
		Press(From + Along * (Step * 72.0) + Across * (Side * 11.0), YawDeg + Side * 7, FVector2D(30, 11), 1, EEnvGenPress::Foot);
	}
	for (int32 Segment = 0; Segment * 0.16f < Metres && Segment < 900; ++Segment)
	{
		Press(From + Along * (Segment * 16.0) + Across * 90.0, YawDeg, FVector2D(40, 20), 1, EEnvGenPress::Tyre);
	}
}

void UEnvGenTracks::Follow()
{
	UWorld* World = GetWorld();
	const APlayerController* Player = World->GetFirstPlayerController();
	if (!Player || !Player->PlayerCameraManager)
	{
		return;
	}
	const FVector Eye = Player->PlayerCameraManager->GetCameraLocation();
	TArray<FOverlapResult> Near;
	FCollisionObjectQueryParams Kinds;
	Kinds.AddObjectTypesToQuery(ECC_Pawn);
	Kinds.AddObjectTypesToQuery(ECC_PhysicsBody);
	Kinds.AddObjectTypesToQuery(ECC_Vehicle);
	World->OverlapMultiByObjectType(Near, Eye, FQuat::Identity, Kinds, FCollisionShape::MakeSphere(WindowCm * 0.6f));
	// How far below a point the ground is, looking past the thing itself.
	const auto Ground = [&](const FVector& From, float Reach, const AActor* Self, FVector& At)
	{
		FHitResult Hit;
		FCollisionQueryParams Query(TEXT("EnvGenTracks"), true, Self);
		if (!World->LineTraceSingleByObjectType(Hit, From, From - FVector(0, 0, Reach), FCollisionObjectQueryParams(ECC_WorldStatic), Query))
		{
			return false;
		}
		At = Hit.Location;
		return true;
	};
	// True once a mover has gone far enough from its last mark.
	const auto Moved = [&](const UObject* Of, FName Part, const FVector& At, double Stride) -> FMover*
	{
		FMover& Mover = Movers.FindOrAdd(Of).FindOrAdd(Part);
		if (FVector::DistSquared2D(Mover.Last, At) < Stride * Stride)
		{
			return nullptr;
		}
		return &Mover;
	};
	TSet<const UObject*> Done;
	for (const FOverlapResult& Overlap : Near)
	{
		AActor* Actor = Overlap.GetActor();
		UPrimitiveComponent* Body = Overlap.GetComponent();
		if (!Actor || !Body)
		{
			continue;
		}
		FVector At;
		if (const ACharacter* Character = Cast<ACharacter>(Actor))
		{
			bool bSeen = false;
			Done.Add(Character, &bSeen);
			if (bSeen || !Character->GetCharacterMovement() || !Character->GetCharacterMovement()->IsMovingOnGround())
			{
				continue;
			}
			const FVector Feet = Character->GetActorLocation();
			FMover* Mover = Moved(Character, NAME_None, Feet, 72);
			if (Mover && Ground(Feet, 300, Character, At))
			{
				const FVector Way = (Feet - Mover->Last).SizeSquared2D() < 40000 ? (Feet - Mover->Last).GetSafeNormal2D() : Character->GetActorForwardVector();
				const float Side = Mover->bLeft ? -1 : 1;
				const float Yaw = float(Way.Rotation().Yaw);
				Press(At + FVector(-Way.Y, Way.X, 0) * Side * 11, Yaw + Side * 7, FVector2D(30, 11), 1, EEnvGenPress::Foot);
				Mover->Last = Feet;
				Mover->bLeft = !Mover->bLeft;
			}
			continue;
		}
		if (const USkeletalMeshComponent* Skeleton = Cast<USkeletalMeshComponent>(Body))
		{
			bool bSeen = false;
			Done.Add(Skeleton, &bSeen);
			for (int32 Bone = 0; !bSeen && Bone < Skeleton->GetNumBones(); ++Bone)
			{
				const FName Name = Skeleton->GetBoneName(Bone);
				if (!Name.ToString().Contains(TEXT("wheel")))
				{
					continue;
				}
				const FVector Hub = Skeleton->GetBoneLocation(Name);
				FMover* Mover = Moved(Skeleton, Name, Hub, 16);
				if (Mover && Ground(Hub, 60, Actor, At))
				{
					const FVector Way = Hub - Mover->Last;
					const bool bJumped = Way.SizeSquared2D() > 1.0e6;
					// A fast wheel covers several segments between looks.
					const int32 Pieces = bJumped ? 1 : FMath::Clamp(FMath::RoundToInt(Way.Size2D() / 16), 1, 60);
					for (int32 Piece = 0; Piece < Pieces; ++Piece)
					{
						Press(At - (bJumped ? FVector::ZeroVector : Way * (double(Piece) / Pieces)), bJumped ? float(Actor->GetActorRotation().Yaw) : float(Way.Rotation().Yaw),
							FVector2D(40, 22), 1, EEnvGenPress::Tyre);
					}
					Mover->Last = Hub;
				}
			}
			if (bSeen || Movers.Contains(Skeleton))
			{
				continue;
			}
		}
		if (!Body->IsSimulatingPhysics() && !Cast<APawn>(Actor))
		{
			continue;
		}
		const FBox Box = Body->Bounds.GetBox();
		const FVector Size = Box.GetSize();
		const FVector Middle = Box.GetCenter();
		if (Size.X > 200 || Size.Y > 200)
		{
			continue;
		}
		const double Across = FMath::Clamp(FMath::Min(Size.X, Size.Y) * 0.7, 4.0, 90.0);
		FMover* Mover = Moved(Body, NAME_None, Middle, FMath::Max(3.0, Across * 0.35));
		if (Mover && Ground(Middle, float(Size.Z / 2 + 4), Actor, At))
		{
			Press(At, float(Body->GetComponentRotation().Yaw), FVector2D(Across), Body->IsSimulatingPhysics() ? FMath::Clamp(Body->GetMass() / 20.f, 0.25f, 1.f) : 0.6f, EEnvGenPress::Round);
			Mover->Last = Middle;
		}
	}
	for (auto It = Movers.CreateIterator(); It; ++It)
	{
		if (!It.Key().IsValid())
		{
			It.RemoveCurrent();
		}
	}
}

void UEnvGenTracks::Draw(TArrayView<const FMark> New, bool bAfresh)
{
	if (bAfresh)
	{
		UKismetRenderingLibrary::ClearRenderTarget2D(this, Target, Rest);
	}
	UCanvas* Canvas = nullptr;
	FVector2D Size;
	FDrawToRenderTargetContext Context;
	UKismetRenderingLibrary::BeginDrawCanvasToRenderTarget(this, Target, Canvas, Size, Context);
	if (Canvas)
	{
		const double Scale = Pixels / WindowCm;
		for (const FMark& Mark : New)
		{
			const FVector2D At = (Mark.At - Corner) * Scale;
			const FVector2D Extent = Mark.Size * Scale;
			if (At.X < -60 || At.Y < -60 || At.X > Pixels + 60 || At.Y > Pixels + 60)
			{
				continue;
			}
			Canvas->K2_DrawTexture(Stamps[int32(Mark.Shape)], At - Extent / 2, Extent, FVector2D::ZeroVector, FVector2D::UnitVector,
				FLinearColor(1, 1, 1, Mark.Weight), BLEND_Translucent, Mark.Yaw, FVector2D(0.5, 0.5));
		}
	}
	UKismetRenderingLibrary::EndDrawCanvasToRenderTarget(this, Context);
}

void UEnvGenTracks::TickComponent(float DeltaTime, ELevelTick TickType, FActorComponentTickFunction* ThisTickFunction)
{
	Super::TickComponent(DeltaTime, TickType, ThisTickFunction);
	const APlayerController* Player = GetWorld()->GetFirstPlayerController();
	if (!Target || !Parameters || Stamps.IsEmpty() || !Player || !Player->PlayerCameraManager)
	{
		return;
	}
	SinceFollow += DeltaTime;
	if (SinceFollow > 0.05f)
	{
		SinceFollow = 0;
		Follow();
	}
	// The map moves in steps of a quarter of its width, so it is redrawn seldom and its pixels stay put on the ground.
	const FVector2D Eye(Player->PlayerCameraManager->GetCameraLocation());
	const FVector2D Centre = Corner + FVector2D(WindowCm / 2);
	bool bAfresh = false;
	if (FMath::Max(FMath::Abs(Eye.X - Centre.X), FMath::Abs(Eye.Y - Centre.Y)) > WindowCm * 0.15)
	{
		const double Step = WindowCm / 8;
		Corner = FVector2D(FMath::RoundToDouble(Eye.X / Step), FMath::RoundToDouble(Eye.Y / Step)) * Step - FVector2D(WindowCm / 2);
		UKismetMaterialLibrary::SetScalarParameterValue(GetWorld(), Parameters, TEXT("TracksX"), float(Corner.X));
		UKismetMaterialLibrary::SetScalarParameterValue(GetWorld(), Parameters, TEXT("TracksY"), float(Corner.Y));
		bAfresh = true;
	}
	SinceFresh += DeltaTime;
	if (SinceFresh > 5 && !Marks.IsEmpty())
	{
		const float Worn = SinceFresh / FMath::Max(MarkSeconds, 1.f) * (1 + 3 * Rain);
		for (FMark& Mark : Marks)
		{
			Mark.Weight -= Worn;
		}
		Marks.RemoveAll([](const FMark& Mark) { return Mark.Weight <= 0.01f; });
		SinceFresh = 0;
		bAfresh = true;
	}
	if (bAfresh)
	{
		Draw(Marks, true);
	}
	else if (Drawn < Marks.Num())
	{
		Draw(TArrayView<const FMark>(Marks).RightChop(Drawn), false);
	}
	Drawn = Marks.Num();
}
