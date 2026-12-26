#include "EnvGenEnvironment.h"
#include "EnvGenSiteInfo.h"
#include "EnvGenTracks.h"

#include "Components/DirectionalLightComponent.h"
#include "Components/ExponentialHeightFogComponent.h"
#include "Components/SkyAtmosphereComponent.h"
#include "Components/SkyLightComponent.h"
#include "Components/VolumetricCloudComponent.h"
#include "Dom/JsonObject.h"
#include "Engine/DirectionalLight.h"
#include "Engine/ExponentialHeightFog.h"
#include "Engine/PostProcessVolume.h"
#include "Engine/SkyLight.h"
#include "Engine/World.h"
#include "Camera/PlayerCameraManager.h"
#include "GameFramework/Pawn.h"
#include "GameFramework/PlayerController.h"
#include "EngineUtils.h"
#include "HAL/FileManager.h"
#include "HAL/IConsoleManager.h"
#include "Kismet/KismetMaterialLibrary.h"
#include "Materials/MaterialInstanceDynamic.h"
#include "Materials/MaterialParameterCollection.h"
#include "Misc/CommandLine.h"
#include "Misc/FileHelper.h"
#include "Common/UdpSocketBuilder.h"
#include "Interfaces/IPv4/IPv4Endpoint.h"
#include "Misc/Parse.h"
#include "Misc/Paths.h"
#include "UnrealClient.h"
#include "SocketSubsystem.h"
#include "Sockets.h"
#include "Serialization/JsonReader.h"
#include "Serialization/JsonSerializer.h"

namespace
{
	// The clear-sky model of the pipeline (envgen/light.py), so a live change matches what a build would have set.
	constexpr double SolarConstantWm2 = 1353.0;
	constexpr double ClearSkyTransmittance = 0.7;
	constexpr double SunLumensPerWatt = 105.0;
	constexpr double SkyShareOfSun = 0.2;
	constexpr double LensAttenuation = 1.2;
	// Below this the sun's own light is faded out; the sky keeps lighting the scene through twilight.
	constexpr double SunFadeStartDeg = 2.0;
	constexpr double SunFadeEndDeg = -6.0;
	// The beam never comes from lower than this: below it the engine's atmosphere lets almost nothing through.
	constexpr double LowestBeamDeg = 1.5;
	// A bright moon, and how far under a meter reading night is exposed.
	constexpr double MoonLux = 0.25;
	constexpr double NightUnderStops = 3.5;
	constexpr double ShadeStops = 0.7;
	// Under a closed canopy there is a twentieth of the light or less. A camera there opens up to this many stops.
	constexpr double DeepShadeStops = 1.8;

	double AirMass(double ElevationDeg)
	{
		return 1.0 / (FMath::Sin(FMath::DegreesToRadians(ElevationDeg)) + 0.50572 * FMath::Pow(6.07995 + ElevationDeg, -1.6364));
	}

	double SunLux(double ElevationDeg)
	{
		return SolarConstantWm2 * FMath::Pow(ClearSkyTransmittance, FMath::Pow(AirMass(FMath::Max(ElevationDeg, 0.5)), 0.678)) * SunLumensPerWatt;
	}

	template <typename T>
	T* FirstActor(const UWorld* World)
	{
		for (TActorIterator<T> It(World); It; ++It)
		{
			return *It;
		}
		return nullptr;
	}

	// How cloud cover, 0 to 1, drives the engine's cloud material: its coverage and density at a clear sky, at
	// the fair-weather sky the build was lit for (cover 0.25), and at a full deck. Console variables, so a project
	// with its own taste in skies can retune them.
	TAutoConsoleVariable<float> CloudCoverageClear(TEXT("envgen.Cloud.CoverageClear"), -0.5f, TEXT("The cloud material's coverage at cloud cover 0."));
	TAutoConsoleVariable<float> CloudCoverageFair(TEXT("envgen.Cloud.CoverageFair"), -0.15f, TEXT("The cloud material's coverage at cloud cover 0.25."));
	TAutoConsoleVariable<float> CloudCoverageFull(TEXT("envgen.Cloud.CoverageFull"), 0.45f, TEXT("The cloud material's coverage at cloud cover 1."));
	TAutoConsoleVariable<float> CloudDensityFair(TEXT("envgen.Cloud.DensityFair"), 0.3f, TEXT("The cloud material's density up to cloud cover 0.25."));
	TAutoConsoleVariable<float> CloudDensityFull(TEXT("envgen.Cloud.DensityFull"), 0.3f, TEXT("The cloud material's density at cloud cover 1."));

	FAutoConsoleCommandWithWorldAndArgs SetCommand(
		TEXT("envgen.Set"),
		TEXT("Set live conditions: envgen.Set time=17.5 day=300 cloud=0.8 fog=0.2 rain=0 snow=0 snowfall=0 wind=6 winddir=270"),
		FConsoleCommandWithWorldAndArgsDelegate::CreateLambda([](const TArray<FString>& Args, UWorld* World)
		{
			if (AEnvGenEnvironment* Environment = AEnvGenEnvironment::Find(World))
			{
				const FString Unknown = Environment->SetFromText(FString::Join(Args, TEXT(" ")));
				if (!Unknown.IsEmpty())
				{
					UE_LOG(LogTemp, Warning, TEXT("envgen.Set: unknown %s"), *Unknown);
				}
			}
			else
			{
				UE_LOG(LogTemp, Warning, TEXT("envgen.Set: this level has no EnvGenEnvironment"));
			}
		}));
}

AEnvGenEnvironment::AEnvGenEnvironment()
{
	PrimaryActorTick.bCanEverTick = true;
	PrimaryActorTick.TickInterval = 0.25f;
	Tracks = CreateDefaultSubobject<UEnvGenTracks>(TEXT("Tracks"));
}

AEnvGenEnvironment* AEnvGenEnvironment::Find(const UWorld* World)
{
	return FirstActor<AEnvGenEnvironment>(World);
}

void AEnvGenEnvironment::SunPosition(double& ElevationDeg, double& AzimuthDeg) const
{
	// Cooper's declination and the hour angle of local solar time: good to a fraction of a degree, with no clock or
	// time zone to get wrong.
	const double Declination = FMath::DegreesToRadians(23.44) * FMath::Sin(2 * UE_DOUBLE_PI * (284 + Conditions.DayOfYear) / 365.0);
	const double Latitude = FMath::DegreesToRadians(LatitudeDeg);
	// The time given is mean solar time, as the pipeline records it; the equation of time makes it the sun's own.
	const double B = 2 * UE_DOUBLE_PI * (Conditions.DayOfYear - 81) / 364.0;
	const double EquationMinutes = 9.87 * FMath::Sin(2 * B) - 7.53 * FMath::Cos(B) - 1.5 * FMath::Sin(B);
	const double Hour = FMath::DegreesToRadians(15.0 * (Conditions.SolarTimeHours + EquationMinutes / 60.0 - 12.0));
	const double SinElevation = FMath::Sin(Latitude) * FMath::Sin(Declination) + FMath::Cos(Latitude) * FMath::Cos(Declination) * FMath::Cos(Hour);
	ElevationDeg = FMath::RadiansToDegrees(FMath::Asin(FMath::Clamp(SinElevation, -1.0, 1.0)));
	// Bearing from north, clockwise: the hour angle is measured westward from south.
	const double Azimuth = FMath::Atan2(FMath::Sin(Hour), FMath::Cos(Hour) * FMath::Sin(Latitude) - FMath::Tan(Declination) * FMath::Cos(Latitude));
	AzimuthDeg = FMath::Fmod(FMath::RadiansToDegrees(Azimuth) + 180.0 + 360.0, 360.0);
}

float AEnvGenEnvironment::Season() const
{
	// Day length at the solstices bounds the year; where the day is between them is the season.
	const double Latitude = FMath::DegreesToRadians(FMath::Clamp(LatitudeDeg, -65.0, 65.0));
	const auto HalfDay = [&](double Declination) { return FMath::Acos(FMath::Clamp(-FMath::Tan(Latitude) * FMath::Tan(Declination), -1.0, 1.0)); };
	const double Now = HalfDay(FMath::DegreesToRadians(23.44) * FMath::Sin(2 * UE_DOUBLE_PI * (284 + Conditions.DayOfYear) / 365.0));
	const double Summer = HalfDay(FMath::DegreesToRadians(LatitudeDeg >= 0 ? 23.44 : -23.44));
	const double Winter = HalfDay(FMath::DegreesToRadians(LatitudeDeg >= 0 ? -23.44 : 23.44));
	return Summer > Winter ? float(FMath::Clamp((Now - Winter) / (Summer - Winter), 0.0, 1.0)) : 1.0f;
}

void AEnvGenEnvironment::Apply()
{
	UWorld* World = GetWorld();
	if (!World)
	{
		return;
	}
	double Elevation = 0, Azimuth = 0;
	SunPosition(Elevation, Azimuth);
	const float Cloud = FMath::Clamp(FMath::Max(Conditions.CloudCover, Conditions.Rain > 0 ? 0.6f + 0.4f * Conditions.Rain : 0.0f), 0.0f, 1.0f);
	const float Murk = FMath::Clamp(FMath::Max(Conditions.Fog, 0.35f * Conditions.Rain), 0.0f, 1.0f);
	// The sun's own light fades out through civil twilight; below that the same light is the moon.
	const double Up = FMath::Clamp((Elevation - SunFadeEndDeg) / (SunFadeStartDeg - SunFadeEndDeg), 0.0, 1.0);
	// The moon is up before the last of the sun's light has gone, so dusk never passes through black: the one
	// light is whichever of the two is the brighter, and `Moon` is the moon's share of it.
	const double MoonRise = FMath::Clamp((-2.0 - Elevation) / 4.0, 0.0, 1.0);
	// Fair-weather cloud is the build's own sky, so it changes nothing. A full deck scatters most of the beam
	// into the sky's light, which the cloud layer itself does; the beam keeps the quarter that still has a direction.
	const double Overcast = FMath::Clamp((Cloud - 0.25) / 0.75, 0.0, 1.0);
	const double Through = FMath::Lerp(1.0, 0.25, FMath::Pow(Overcast, 1.5));
	const double Direct = 1.0 - FMath::SmoothStep(0.15, 0.85, Overcast);
	// Lux on a surface facing the light, and on level ground, as the camera's exposure is set for.
	const double SunPart = SunLux(FMath::Max(Elevation, LowestBeamDeg)) * Up * Up * Through;
	const double MoonPart = MoonLux * MoonRise * Through;
	const double Moon = MoonPart / FMath::Max(MoonPart + SunPart, 1e-9);
	const bool bMoonLeads = MoonPart > SunPart;
	const double BeamLux = FMath::Max(SunPart, MoonPart);
	const double SkyLux = SunLux(FMath::Max(Elevation, 5.0)) * SkyShareOfSun
		* FMath::Max(FMath::Sin(FMath::DegreesToRadians(FMath::Max(Elevation, 0.0))), 0.08)
		* (Elevation < 0 ? FMath::Pow(2.0, Elevation * 1.1) : 1.0) * FMath::Lerp(1.0, 0.7, Overcast)
		// The engine's sky is lit by the beam, so it dims as the beam fades; a meter set for more would read black.
		* (Elevation < SunFadeStartDeg ? FMath::Max(Up * Up, 0.0) : 1.0);
	const double BeamHeightDeg = bMoonLeads ? FMath::Clamp(-Elevation, 15.0, 60.0) : FMath::Max(Elevation, LowestBeamDeg);
	// What a meter reads: level ground under a high sun, and the surfaces that face a low one.
	const double GroundLux = BeamLux * FMath::Max(FMath::Sin(FMath::DegreesToRadians(BeamHeightDeg)), 0.4) + SkyLux + MoonLux * 0.1 * Moon;

	ADirectionalLight* Sun = FirstActor<ADirectionalLight>(World);
	ASkyAtmosphere* Atmosphere = FirstActor<ASkyAtmosphere>(World);
	if (Sun)
	{
		UDirectionalLightComponent* Beam = CastChecked<UDirectionalLightComponent>(Sun->GetLightComponent());
		// +X is grid north, +Y east; light travels away from its source. The moon stands opposite the sun.
		const double GridAzimuth = Azimuth + TrueNorthFromGridNorthDeg + (bMoonLeads ? 180.0 : 0.0);
		Sun->SetActorRotation(FRotator(-BeamHeightDeg, GridAzimuth + 180.0, 0));
		// The atmosphere dims the beam along its path; the light is given the strength above it that leaves
		// the wanted lux at the ground.
		const double Outer = Atmosphere
			? Atmosphere->GetComponent()->GetAtmosphericLightToMatchIlluminanceOnGround(-Beam->GetForwardVector(), float(BeamLux))
			: BeamLux;
		Beam->SetIntensity(float(FMath::Max(Outer, 0.0)));
		Beam->SetLightColor(FLinearColor::LerpUsingHSV(FLinearColor::White, FLinearColor(0.62f, 0.74f, 1.0f), float(Moon)));
		// Under cloud the light comes from the whole sky, so shadows soften and then go. The beam still lights the cloud,
		// which is where the sky's brightness comes from, but the ground gets that light from the sky instead.
		Beam->SetDiffuseScale(float(Direct));
		Beam->SetSpecularScale(float(Direct));
		Beam->SetLightSourceAngle(float(FMath::Lerp(0.5357, 6.0, FMath::Min(Overcast * 2.0, 1.0))));
		Beam->SetCastShadows(BeamLux > 0.01 && Direct > 0.03);
	}
	if (ASkyLight* Sky = FirstActor<ASkyLight>(World))
	{
		const double Moved = BeamLux * (1.0 - Direct) * FMath::Sin(FMath::DegreesToRadians(BeamHeightDeg));
		Sky->GetLightComponent()->SetIntensity(float(FMath::Clamp(1.0 + Moved / FMath::Max(SkyLux, 1e-6), 1.0, 4.5)));
		// Light through cloud is close to white, where the open sky's is blue; a camera set for it shows it neutral.
		Sky->GetLightComponent()->SetLightColor(FMath::Lerp(FLinearColor::White, FLinearColor(1.0f, 0.93f, 0.82f), float(1.0 - Direct)));
	}

	if (AVolumetricCloud* Clouds = FirstActor<AVolumetricCloud>(World))
	{
		if (UVolumetricCloudComponent* Volume = Clouds->FindComponentByClass<UVolumetricCloudComponent>())
		{
			UMaterialInterface* Base = Volume->GetMaterial();
			if (!CloudMaterial && Base)
			{
				CloudMaterial = UMaterialInstanceDynamic::Create(Base, this);
				Volume->SetMaterial(CloudMaterial);
			}
			if (CloudMaterial)
			{
				const float Below = FMath::Clamp(Cloud / 0.25f, 0.0f, 1.0f);
				CloudMaterial->SetScalarParameterValue(TEXT("Cloud_GlobalCoverage"), Cloud < 0.25f
					? FMath::Lerp(CloudCoverageClear.GetValueOnGameThread(), CloudCoverageFair.GetValueOnGameThread(), Below)
					: FMath::Lerp(CloudCoverageFair.GetValueOnGameThread(), CloudCoverageFull.GetValueOnGameThread(), float(Overcast)));
				CloudMaterial->SetScalarParameterValue(TEXT("Cloud_GlobalDensity"),
					FMath::Lerp(CloudDensityFair.GetValueOnGameThread(), CloudDensityFull.GetValueOnGameThread(), float(Overcast)));
			}
			// Rain cloud sits lower and is deeper than fair-weather cloud.
			Volume->SetLayerBottomAltitude(FMath::Lerp(1.8f, 0.7f, Conditions.Rain));
			Volume->SetLayerHeight(FMath::Lerp(2.0f, 4.0f, FMath::Max(Conditions.Rain, Cloud * 0.5f)));
		}
	}

	if (AExponentialHeightFog* FogActor = FirstActor<AExponentialHeightFog>(World))
	{
		UExponentialHeightFogComponent* Haze = FogActor->GetComponent();
		// Visibility falls from tens of kilometres on a clear day to about a hundred metres in dense fog.
		Haze->SetFogDensity(FMath::Lerp(0.0002f, 0.035f, FMath::Pow(Murk, 2.0f)));
		Haze->SetStartDistance(FMath::Lerp(15000.0f, 0.0f, FMath::Min(1.0f, Murk * 3)));
		Haze->SetFogMaxOpacity(FMath::Lerp(0.35f, 1.0f, FMath::Min(1.0f, Murk * 2)));
		Haze->SetFogHeightFalloff(FMath::Lerp(0.2f, 0.03f, Murk));
		// Clear air takes its colour from the atmosphere. Fog and rain are water, which scatters the light that
		// reaches it: nearly white, as bright as a white card in the same light.
		const float Lit = float(GroundLux / UE_DOUBLE_PI * 0.85 * FMath::Min(1.0f, Murk * 4));
		Haze->SetFogInscatteringColor(FLinearColor(0.92f * Lit, 0.96f * Lit, 1.0f * Lit));
	}

	if (bExposureFollowsLight)
	{
		if (APostProcessVolume* Post = FirstActor<APostProcessVolume>(World))
		{
			// An eye, or a camera on automatic, takes most of the orange out of a low sun's light: evening stays warm, but
			// green is still green in it. Not by day, and not by moonlight, which is meant to look blue.
			const double Low = FMath::Clamp((14.0 - Elevation) / 13.0, 0.0, 1.0) * Direct * (bMoonLeads ? 0.0 : 1.0);
			Post->Settings.bOverride_WhiteTemp = true;
			Post->Settings.WhiteTemp = float(FMath::Lerp(6500.0, 4300.0, Low));
			// A camera in failing light is left under what a meter would ask for, more so the less light there is:
			// dusk darkens by degrees from a lit street's worth of light down to moonlight, and night looks like night.
			const double Dim = FMath::Clamp(FMath::Log2(400.0 / FMath::Max(GroundLux, 1e-4)) / FMath::Log2(400.0 / 0.3), 0.0, 1.0);
			const double Ev = FMath::Log2(FMath::Max(GroundLux, 1e-4) / (LensAttenuation * UE_DOUBLE_PI)) + ExposureOffsetEv + NightUnderStops * Dim
				// Under cloud the sky is most of the light and all of the glare: a photographer opens up for the ground.
				- 0.6 * (1.0 - Direct) * (1.0 - Dim);
			Post->Settings.bOverride_AutoExposureMinBrightness = true;
			Post->Settings.bOverride_AutoExposureMaxBrightness = true;
			// In shade the camera may open up to this far below the open-ground exposure, as the build allows.
			// Not at night, which is meant to stay dark.
			OpenGroundEv = Ev;
			ShadeAllowed = 1.0 - Dim;
			Post->Settings.AutoExposureMinBrightness = float(Ev - FMath::Lerp(ShadeStops, DeepShadeStops, double(SkyShut)) * ShadeAllowed);
			Post->Settings.AutoExposureMaxBrightness = float(Ev);
		}
	}

	if (Parameters)
	{
		const double Wind = FMath::DegreesToRadians(Conditions.WindFromDeg + 180.0 + TrueNorthFromGridNorthDeg);
		const auto Set = [&](const TCHAR* Name, float Value) { UKismetMaterialLibrary::SetScalarParameterValue(World, Parameters, Name, Value); };
		Set(TEXT("Season"), Season());
		// Broadleaf trees come into leaf in spring, turn in autumn and stand bare in winter: later in spring and
		// earlier in autumn the further from the equator, about three days a degree either side of 38.
		const double Day = LatitudeDeg >= 0 ? Conditions.DayOfYear : FMath::Fmod(Conditions.DayOfYear + 182.0, 365.0);
		const double Shift = (FMath::Abs(LatitudeDeg) - 38.0) * 3.0;
		const auto Ramp = [](double X, double From, double To) { return FMath::Clamp((X - From) / (To - From), 0.0, 1.0); };
		const float Leaf = float(Ramp(Day, 85 + Shift, 125 + Shift) * (1.0 - Ramp(Day, 288 - Shift, 325 - Shift)));
		Set(TEXT("Leaf"), Leaf);
		// A fallen leaf is cut out of the crown, which only the engine's full geometry can show; its simplified
		// form at a distance keeps every leaf. Bare crowns are cheap to draw, so while leaves are down the
		// geometry is kept finer and the trees a walker or a low flight sees stand bare.
		if (IConsoleVariable* Detail = IConsoleManager::Get().FindConsoleVariable(TEXT("r.Nanite.MaxPixelsPerEdge")))
		{
			if (NaniteDetail <= 0)
			{
				NaniteDetail = Detail->GetFloat();
			}
			Detail->Set(NaniteDetail * FMath::Lerp(0.45f, 1.0f, Leaf), ECVF_SetByCode);
		}
		Set(TEXT("Autumn"), float(Ramp(Day, 268 - Shift, 300 - Shift)));
		// Grass and low growth go to straw after the hard frosts and green up again in spring, more so the
		// further from the equator.
		const double Asleep = Day < 180 ? 1.0 - Ramp(Day, 70 + Shift, 110 + Shift) : Ramp(Day, 305 - Shift, 345 - Shift);
		Set(TEXT("Dormant"), float(Asleep * 0.85 * Ramp(FMath::Abs(LatitudeDeg), 28, 40)));
		// In between it grows: fullest in late spring, held back a little by high summer, picking up into autumn.
		const double Heat = Ramp(Day, 190 + Shift, 215 + Shift) * (1.0 - Ramp(Day, 245 - Shift, 270 - Shift));
		Set(TEXT("Lush"), float((1.0 - Asleep) * (1.0 - 0.35 * Heat) * (1.0 - Ramp(Day, 290 - Shift, 335 - Shift))));
		if (!HasActorBegunPlay())
		{
			// A still level shows rain that has been falling for a while.
			StandingWater = FMath::Clamp(Conditions.Rain * 1.5f, 0.0f, 1.0f);
		}
		ApplyWater();
		Set(TEXT("Snow"), Conditions.Snow);
		Set(TEXT("Rainfall"), Conditions.Rain);
		Set(TEXT("Snowfall"), Conditions.Snowfall);
		Set(TEXT("WindSpeed"), Conditions.WindSpeedMps);
		// The direction the air moves towards, in world X (north) and Y (east).
		Set(TEXT("WindDirX"), float(FMath::Cos(Wind)));
		Set(TEXT("WindDirY"), float(FMath::Sin(Wind)));
		Set(TEXT("Daylight"), float(Up * Through));
	}
}

void AEnvGenEnvironment::SetConditions(const FEnvGenConditions& NewConditions)
{
	Conditions = NewConditions;
	Conditions.SolarTimeHours = FMath::Fmod(FMath::Fmod(Conditions.SolarTimeHours, 24.0f) + 24.0f, 24.0f);
	Conditions.DayOfYear = FMath::Clamp(Conditions.DayOfYear, 1, 365);
	Apply();
}

void AEnvGenEnvironment::SetSolarTime(float Hours)
{
	FEnvGenConditions Next = Conditions;
	Next.SolarTimeHours = Hours;
	SetConditions(Next);
}

void AEnvGenEnvironment::SetDayOfYear(int32 Day)
{
	FEnvGenConditions Next = Conditions;
	Next.DayOfYear = Day;
	SetConditions(Next);
}

void AEnvGenEnvironment::SetWeather(float CloudCover, float Fog, float Rain, float Snow)
{
	FEnvGenConditions Next = Conditions;
	Next.CloudCover = FMath::Clamp(CloudCover, 0.0f, 1.0f);
	Next.Fog = FMath::Clamp(Fog, 0.0f, 1.0f);
	Next.Rain = FMath::Clamp(Rain, 0.0f, 1.0f);
	Next.Snow = FMath::Clamp(Snow, 0.0f, 1.0f);
	SetConditions(Next);
}

void AEnvGenEnvironment::SetStandingWater(float Share)
{
	StandingWater = FMath::Clamp(Share, 0.0f, 1.0f);
	ApplyWater();
}

void AEnvGenEnvironment::ApplyWater()
{
	Tracks->Softness = FMath::Clamp(FMath::Max(Conditions.Rain * 1.5f, StandingWater), 0.0f, 1.0f);
	Tracks->Rain = Conditions.Rain;
	if (Parameters)
	{
		// The ground stays dark for as long as its puddles last.
		UKismetMaterialLibrary::SetScalarParameterValue(GetWorld(), Parameters, TEXT("Wetness"),
			FMath::Clamp(FMath::Max(Conditions.Rain * 1.5f, StandingWater * 0.8f), 0.0f, 1.0f));
		UKismetMaterialLibrary::SetScalarParameterValue(GetWorld(), Parameters, TEXT("Puddles"), StandingWater);
		// Dry ground gives up dust to a fresh wind.
		const float Dry = 1.0f - FMath::Clamp(FMath::Max(Conditions.Rain * 3, StandingWater * 2) + Conditions.Snow * 2 + Conditions.Snowfall, 0.0f, 1.0f);
		UKismetMaterialLibrary::SetScalarParameterValue(GetWorld(), Parameters, TEXT("Dust"),
			Dry * FMath::Clamp((Conditions.WindSpeedMps - 5.0f) / 9.0f, 0.0f, 1.0f));
	}
}

void AEnvGenEnvironment::SetWind(float SpeedMps, float FromDeg)
{
	FEnvGenConditions Next = Conditions;
	Next.WindSpeedMps = FMath::Max(0.0f, SpeedMps);
	Next.WindFromDeg = FMath::Fmod(FMath::Fmod(FromDeg, 360.0f) + 360.0f, 360.0f);
	SetConditions(Next);
}

FString AEnvGenEnvironment::SetFromText(const FString& Text)
{
	FEnvGenConditions Next = Conditions;
	TOptional<float> Standing;
	TArray<FString> Words, Unknown;
	Text.ParseIntoArrayWS(Words);
	for (const FString& Word : Words)
	{
		FString Key, Value;
		if (!Word.Split(TEXT("="), &Key, &Value))
		{
			Unknown.Add(Word);
			continue;
		}
		const float Number = FCString::Atof(*Value);
		Key = Key.ToLower();
		if (Key == TEXT("time") || Key == TEXT("solar_time_hours")) Next.SolarTimeHours = Number;
		else if (Key == TEXT("day") || Key == TEXT("day_of_year")) Next.DayOfYear = FMath::RoundToInt(Number);
		else if (Key == TEXT("cloud") || Key == TEXT("cloud_cover")) Next.CloudCover = FMath::Clamp(Number, 0.0f, 1.0f);
		else if (Key == TEXT("fog")) Next.Fog = FMath::Clamp(Number, 0.0f, 1.0f);
		else if (Key == TEXT("rain")) Next.Rain = FMath::Clamp(Number, 0.0f, 1.0f);
		else if (Key == TEXT("puddles")) Standing = Number;
		else if (Key == TEXT("snow")) Next.Snow = FMath::Clamp(Number, 0.0f, 1.0f);
		else if (Key == TEXT("snowfall")) Next.Snowfall = FMath::Clamp(Number, 0.0f, 1.0f);
		else if (Key == TEXT("wind") || Key == TEXT("wind_speed_mps")) Next.WindSpeedMps = FMath::Max(0.0f, Number);
		else if (Key == TEXT("winddir") || Key == TEXT("wind_from_deg")) Next.WindFromDeg = Number;
		else Unknown.Add(Key);
	}
	SetConditions(Next);
	if (Standing)
	{
		SetStandingWater(*Standing);
	}
	return FString::Join(Unknown, TEXT(", "));
}

void AEnvGenEnvironment::ReadConditionsFile()
{
	const FDateTime Stamp = IFileManager::Get().GetTimeStamp(*ConditionsFile);
	if (Stamp == FDateTime::MinValue() || Stamp == ConditionsFileStamp)
	{
		return;
	}
	FString Text;
	TSharedPtr<FJsonObject> Root;
	// A writer may be part-way through the file; it is read again on the next check.
	if (!FFileHelper::LoadFileToString(Text, *ConditionsFile) || !FJsonSerializer::Deserialize(TJsonReaderFactory<>::Create(Text), Root) || !Root)
	{
		return;
	}
	ConditionsFileStamp = Stamp;
	FString Words;
	for (const auto& Field : Root->Values)
	{
		double Number = 0;
		if (Field.Value->TryGetNumber(Number))
		{
			Words += FString::Printf(TEXT("%s=%f "), *Field.Key, Number);
		}
	}
	SetFromText(Words);
}

void AEnvGenEnvironment::BeginPlay()
{
	Super::BeginPlay();
	// Grass is planted square by square as a viewer nears. Planted only just past where it starts to show, a square
	// comes up in plain sight; planted well beyond, it is there, sunk, before its first tuft rises. Set here so any
	// project the map is dropped into has it; a project that sets its own values in its console settings keeps them.
	for (const TPair<const TCHAR*, float>& Setting : {TPair<const TCHAR*, float>(TEXT("grass.GuardBandMultiplier"), 1.6f),
		TPair<const TCHAR*, float>(TEXT("grass.GuardBandDiscardMultiplier"), 1.8f), TPair<const TCHAR*, float>(TEXT("grass.MaxCreatePerFrame"), 4.f)})
	{
		if (IConsoleVariable* Variable = IConsoleManager::Get().FindConsoleVariable(Setting.Key))
		{
			Variable->Set(Setting.Value, ECVF_SetByScalability);
		}
	}
	FParse::Value(FCommandLine::Get(), TEXT("EnvGenConditions="), ConditionsFile);
	FString Initial;
	// Until something is set, the level keeps the light the build fitted to the imagery.
	if (FParse::Value(FCommandLine::Get(), TEXT("EnvGenSet="), Initial))
	{
		SetFromText(Initial.Replace(TEXT(","), TEXT(" ")));
	}
	// A program outside the game (a flight script, a test harness) changes the conditions by sending the same
	// words to this port: "time=18 rain=0.8". Loopback only: nothing off this machine can reach it.
	int32 Port = 0;
	if (FParse::Value(FCommandLine::Get(), TEXT("EnvGenControl="), Port) && Port > 0 && Port < 65536)
	{
		ControlSocket = FUdpSocketBuilder(TEXT("EnvGenControl")).AsNonBlocking().AsReusable()
			.BoundToEndpoint(FIPv4Endpoint(FIPv4Address(127, 0, 0, 1), uint16(Port))).WithReceiveBufferSize(1 << 16).Build();
		UE_LOG(LogTemp, Display, TEXT("EnvGen: %s conditions on UDP 127.0.0.1:%d"), ControlSocket ? TEXT("taking") : TEXT("could not open a socket for"), Port);
	}
}

void AEnvGenEnvironment::EndPlay(const EEndPlayReason::Type Reason)
{
	if (NaniteDetail > 0)
	{
		if (IConsoleVariable* Detail = IConsoleManager::Get().FindConsoleVariable(TEXT("r.Nanite.MaxPixelsPerEdge")))
		{
			Detail->Set(NaniteDetail, ECVF_SetByCode);
		}
		NaniteDetail = 0;
	}
	if (ControlSocket)
	{
		ControlSocket->Close();
		ISocketSubsystem::Get(PLATFORM_SOCKETSUBSYSTEM)->DestroySocket(ControlSocket);
		ControlSocket = nullptr;
	}
	Super::EndPlay(Reason);
}

void AEnvGenEnvironment::ReadControlPort()
{
	uint32 Waiting = 0;
	uint8 Bytes[1024];
	const TSharedRef<FInternetAddr> Sender = ISocketSubsystem::Get(PLATFORM_SOCKETSUBSYSTEM)->CreateInternetAddr();
	while (ControlSocket->HasPendingData(Waiting))
	{
		int32 Read = 0;
		if (!ControlSocket->RecvFrom(Bytes, sizeof(Bytes) - 1, Read, *Sender) || Read <= 0)
		{
			break;
		}
		Bytes[Read] = 0;
		FString Words = FString(UTF8_TO_TCHAR(reinterpret_cast<const char*>(Bytes))).Replace(TEXT(","), TEXT(" "));
		// "shot=NAME" saves what the game window shows to Saved/Screenshots/EnvGen/NAME.png; the name is kept to
		// letters, digits, - and _ so that nothing can be written anywhere else.
		FString Shot;
		if (FParse::Value(*Words, TEXT("shot="), Shot))
		{
			Words.ReplaceInline(*(TEXT("shot=") + Shot), TEXT(""));
			FString Name;
			for (const TCHAR Letter : Shot)
			{
				if (FChar::IsAlnum(Letter) || Letter == TEXT('-') || Letter == TEXT('_'))
				{
					Name.AppendChar(Letter);
				}
			}
			if (!Name.IsEmpty())
			{
				FScreenshotRequest::RequestScreenshot(FPaths::ProjectSavedDir() / TEXT("Screenshots/EnvGen") / Name.Left(64) + TEXT(".png"), false, false);
			}
		}
		// "view=NORTH:EAST:ABOVE:YAW:PITCH" stands the first player there to look: metres north and east of the map's
		// origin, metres above the ground at that spot, compass degrees, and degrees up from level.
		FString View;
		if (FParse::Value(*Words, TEXT("view="), View))
		{
			Words.ReplaceInline(*(TEXT("view=") + View), TEXT(""));
			TArray<FString> Parts;
			View.ParseIntoArray(Parts, TEXT(":"));
			APlayerController* Player = GetWorld()->GetFirstPlayerController();
			if (Parts.Num() >= 3 && Player)
			{
				FVector Spot(FCString::Atod(*Parts[0]) * 100.0, FCString::Atod(*Parts[1]) * 100.0, 0.0);
				FHitResult Ground;
				FCollisionQueryParams Query(TEXT("EnvGenView"), true);
				Query.AddIgnoredActor(Player->GetPawn());
				// The first thing under the sky that is not a tree or a post: paving is ground too.
				while (GetWorld()->LineTraceSingleByChannel(Ground, Spot + FVector(0, 0, 1000000.0), Spot - FVector(0, 0, 1000000.0), ECC_WorldStatic, Query))
				{
					const AActor* Met = Ground.GetActor();
					if (!Met || !Met->ActorHasTag(EnvGenStandingTag()) || Met->ActorHasTag(FName(TEXT("EnvGenPaving"))))
					{
						Spot.Z = Ground.Location.Z;
						break;
					}
					Query.AddIgnoredActor(Met);
				}
				Spot.Z += FCString::Atod(*Parts[2]) * 100.0;
				const FRotator Facing(Parts.Num() > 4 ? FCString::Atod(*Parts[4]) : 0.0, Parts.Num() > 3 ? FCString::Atod(*Parts[3]) : 0.0, 0.0);
				if (APawn* Pawn = Player->GetPawn())
				{
					Pawn->TeleportTo(Spot, FRotator(0, Facing.Yaw, 0), false, true);
				}
				Player->SetControlRotation(Facing);
			}
		}
		// "walk=NORTH:EAST:YAW:METRES" leaves a walker's footprints and a wheel's rut there, to see how the earth takes them.
		FString Walk;
		const bool bWalk = FParse::Value(*Words, TEXT("walk="), Walk);
		if (bWalk)
		{
			Words.ReplaceInline(*(TEXT("walk=") + Walk), TEXT(""));
		}
		const FString Unknown = SetFromText(Words);
		TArray<FString> Along;
		if (bWalk && Walk.ParseIntoArray(Along, TEXT(":")) == 4)
		{
			Tracks->Walk(FVector(FCString::Atod(*Along[0]) * 100.0, FCString::Atod(*Along[1]) * 100.0, 0), FCString::Atof(*Along[2]), FCString::Atof(*Along[3]));
		}
		// The sender hears what was not understood, or "ok".
		const FTCHARToUTF8 Reply(Unknown.IsEmpty() ? TEXT("ok") : *(TEXT("unknown: ") + Unknown));
		int32 Sent = 0;
		ControlSocket->SendTo(reinterpret_cast<const uint8*>(Reply.Get()), Reply.Length(), Sent, *Sender);
	}
}

void AEnvGenEnvironment::RefreshShadows(float DeltaSeconds)
{
	// The engine keeps the shadows it has drawn. Just after a start or a jump it draws them from the coarse shapes that
	// are loaded first, and a coarse hillside kept that way shades the fine one. Drawing them once more when the detail
	// is in, and again every so often on the move, costs a frame each; not keeping any costs every frame dearly.
	const APlayerController* Player = GetWorld()->GetFirstPlayerController();
	if (!Player || !Player->PlayerCameraManager)
	{
		return;
	}
	constexpr double AfreshEveryCm = 4000;
	const FVector Eye = Player->PlayerCameraManager->GetCameraLocation();
	if (FVector::DistSquared(Eye, ShadowsFrom) > FMath::Square(AfreshEveryCm))
	{
		ShadowsFrom = Eye;
		ShadowsDue = 1.0f;
		ShadowsDueAgain = 4.0f;
	}
	bool bNow = false;
	for (float* Due : {&ShadowsDue, &ShadowsDueAgain})
	{
		if (*Due > 0)
		{
			*Due -= DeltaSeconds;
			bNow |= *Due <= 0;
		}
	}
	ADirectionalLight* Sun = bNow ? FirstActor<ADirectionalLight>(GetWorld()) : nullptr;
	if (Sun)
	{
		// A sun that has moved casts its shadows afresh; a fiftieth of a degree, there and back, is never seen.
		bSunNudged = !bSunNudged;
		Sun->AddActorWorldRotation(FRotator(0, bSunNudged ? 0.02 : -0.02, 0));
	}
}

void AEnvGenEnvironment::OpenInShade(float DeltaSeconds)
{
	const APlayerController* Player = GetWorld()->GetFirstPlayerController();
	if (!bExposureFollowsLight || ShadeAllowed <= 0 || !Player || !Player->PlayerCameraManager)
	{
		return;
	}
	SkyCheckDue -= DeltaSeconds;
	if (SkyCheckDue <= 0)
	{
		SkyCheckDue = 0.2f;
		FCollisionQueryParams Query;
		Query.AddIgnoredActor(Player->GetPawn());
		const FVector Eye = Player->PlayerCameraManager->GetCameraLocation();
		int32 Shut = 0;
		constexpr int32 Looks = 13;
		for (int32 Look = 0; Look < Looks; ++Look)
		{
			// Straight up, then six ways leaning a little and six leaning more.
			const double Lean = Look == 0 ? 0.0 : Look <= 6 ? 25.0 : 50.0;
			const FVector Way = FRotator(90.0 - Lean, 60.0 * Look + (Look > 6 ? 30.0 : 0.0), 0).Vector();
			FHitResult Hit;
			Shut += GetWorld()->LineTraceSingleByChannel(Hit, Eye, Eye + Way * 6000.0, ECC_Visibility, Query);
		}
		// A lone tree shuts out part of the sky and the light still comes in from the side.
		SkyShutNow = FMath::SmoothStep(0.45f, 1.0f, float(Shut) / Looks);
	}
	const float Before = SkyShut;
	SkyShut = FMath::FInterpTo(SkyShut, SkyShutNow, DeltaSeconds, 1.5f);
	if (SkyShut != Before)
	{
		if (APostProcessVolume* Post = FirstActor<APostProcessVolume>(GetWorld()))
		{
			Post->Settings.AutoExposureMinBrightness = float(OpenGroundEv - FMath::Lerp(ShadeStops, DeepShadeStops, double(SkyShut)) * ShadeAllowed);
		}
	}
}

void AEnvGenEnvironment::Tick(float DeltaSeconds)
{
	Super::Tick(DeltaSeconds);
	RefreshShadows(DeltaSeconds);
	OpenInShade(DeltaSeconds);
	const float Before = StandingWater;
	const float Full = FMath::Clamp(Conditions.Rain * 1.5f, 0.0f, 1.0f);
	StandingWater = StandingWater < Full ? FMath::Min(Full, StandingWater + DeltaSeconds * Conditions.Rain / FMath::Max(FillSeconds, 0.01f))
		: FMath::Max(Full, StandingWater - DeltaSeconds / FMath::Max(DrySeconds, 0.01f));
	if (StandingWater != Before)
	{
		ApplyWater();
	}
	if (!ConditionsFile.IsEmpty())
	{
		ReadConditionsFile();
	}
	if (ControlSocket)
	{
		ReadControlPort();
	}
}

