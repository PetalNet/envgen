#pragma once

#include "CoreMinimal.h"
#include "GameFramework/Info.h"
#include "EnvGenEnvironment.generated.h"

class UDirectionalLightComponent;
class UExponentialHeightFogComponent;
class UMaterialInstanceDynamic;
class UMaterialParameterCollection;
class USkyAtmosphereComponent;
class UVolumetricCloudComponent;
class APostProcessVolume;

/** The conditions a map is shown under. Every value can change while the map runs. */
USTRUCT(BlueprintType)
struct ENVGEN_API FEnvGenConditions
{
	GENERATED_BODY()

	/** Local solar time in hours, 0 to 24: 12 is the sun at its highest. */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "Conditions", meta = (ClampMin = 0, ClampMax = 24))
	float SolarTimeHours = 12;

	/** Day of the year, 1 to 365: sets the sun's path and the season. */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "Conditions", meta = (ClampMin = 1, ClampMax = 365))
	int32 DayOfYear = 172;

	/** Share of the sky covered by cloud, 0 clear to 1 overcast. */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "Conditions", meta = (ClampMin = 0, ClampMax = 1))
	float CloudCover = 0.25f;

	/** Haze and fog, 0 a clear day to 1 dense fog. */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "Conditions", meta = (ClampMin = 0, ClampMax = 1))
	float Fog = 0;

	/** Rain, 0 dry to 1 heavy: darkens and wets surfaces and thickens the air. */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "Conditions", meta = (ClampMin = 0, ClampMax = 1))
	float Rain = 0;

	/** Snow lying on the ground, 0 none to 1 full cover. */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "Conditions", meta = (ClampMin = 0, ClampMax = 1))
	float Snow = 0;

	/** Snow falling, 0 none to 1 heavy. Rain falls as `Rain` says; neither changes what lies on the ground by itself. */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "Conditions", meta = (ClampMin = 0, ClampMax = 1))
	float Snowfall = 0;

	/** Wind speed in metres a second at 10 m. */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "Conditions", meta = (ClampMin = 0, ClampMax = 40))
	float WindSpeedMps = 2;

	/** Where the wind comes from, in degrees clockwise from true north. */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "Conditions", meta = (ClampMin = 0, ClampMax = 360))
	float WindFromDeg = 225;
};

/**
 * Applies conditions to the level: sun, sky, cloud, fog, exposure, and the material parameters that vegetation and
 * ground read (season, wetness, snow, wind). One per level, written by the level build with the conditions of the
 * target date.
 *
 * Conditions are set live in any of three ways:
 *   Blueprint or C++    SetConditions, or the single setters
 *   console             envgen.Set time=17.5 day=300 cloud=0.8 fog=0.2 rain=0 puddles=0 snow=0 snowfall=0 wind=6 winddir=270
 *   a file              start with -EnvGenConditions=<file.json>; the file is read again whenever it changes
 *
 * The file holds any of: solar_time_hours, day_of_year, cloud_cover, fog, rain, snow, snowfall, wind_speed_mps, wind_from_deg.
 */
UCLASS()
class ENVGEN_API AEnvGenEnvironment : public AInfo
{
	GENERATED_BODY()

public:
	AEnvGenEnvironment();

	UPROPERTY(EditAnywhere, BlueprintReadOnly, Category = "Conditions")
	FEnvGenConditions Conditions;

	/** Latitude of the site, which sets the sun's path. Written by the level build. */
	UPROPERTY(EditAnywhere, Category = "Site")
	double LatitudeDeg = 40;

	/** Bearing of true north from world +X, positive towards +Y. Written by the level build. */
	UPROPERTY(EditAnywhere, Category = "Site")
	double TrueNorthFromGridNorthDeg = 0;

	/** Added to the exposure computed for the light: a tuned engine offset, written by the level build. */
	UPROPERTY(EditAnywhere, Category = "Exposure")
	float ExposureOffsetEv = 0.95f;

	/** When set, exposure follows the light as a camera's would. When clear, it stays where the build put it. */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "Exposure")
	bool bExposureFollowsLight = true;

	/** How full the hollows, potholes and cracks stand with rain, 0 dry to 1 brimming. Follows the rain by itself. */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "Conditions", meta = (ClampMin = 0, ClampMax = 1))
	float StandingWater = 0;

	/** Seconds of heavy rain that fill the hollows, and seconds without rain that dry them out again. */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "Conditions", meta = (ClampMin = 0))
	float FillSeconds = 120;
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "Conditions", meta = (ClampMin = 0))
	float DrySeconds = 900;

	/** Footprints, ruts and dents in bare earth. */
	UPROPERTY(VisibleAnywhere, BlueprintReadOnly, Category = "Tracks")
	TObjectPtr<class UEnvGenTracks> Tracks;

	/** Scalars written for materials: Season, Leaf, Autumn, Dormant, Wetness, Puddles, Dust, Snow, Rainfall, Snowfall, WindSpeed, WindDirX, WindDirY, Daylight. Optional. */
	UPROPERTY(EditAnywhere, Category = "Materials")
	TObjectPtr<UMaterialParameterCollection> Parameters;

	UFUNCTION(BlueprintCallable, Category = "EnvGen")
	void SetConditions(const FEnvGenConditions& NewConditions);

	UFUNCTION(BlueprintCallable, Category = "EnvGen")
	void SetSolarTime(float Hours);

	UFUNCTION(BlueprintCallable, Category = "EnvGen")
	void SetDayOfYear(int32 Day);

	UFUNCTION(BlueprintCallable, Category = "EnvGen")
	void SetWeather(float CloudCover, float Fog, float Rain, float Snow);

	/** Fills or empties the hollows at once, instead of waiting for the rain. */
	UFUNCTION(BlueprintCallable, Category = "EnvGen")
	void SetStandingWater(float Share);

	UFUNCTION(BlueprintCallable, Category = "EnvGen")
	void SetWind(float SpeedMps, float FromDeg);

	/** Sets values from "key=value" words, as the console command takes them. Returns the keys it did not know. */
	UFUNCTION(BlueprintCallable, Category = "EnvGen")
	FString SetFromText(const FString& Text);

	/** Sun elevation in degrees above the horizon and its bearing clockwise from true north, for the conditions. */
	UFUNCTION(BlueprintPure, Category = "EnvGen")
	void SunPosition(double& ElevationDeg, double& AzimuthDeg) const;

	/** 0 in midwinter to 1 in midsummer, by how long the day is at this latitude. */
	UFUNCTION(BlueprintPure, Category = "EnvGen")
	float Season() const;

	static AEnvGenEnvironment* Find(const UWorld* World);

	/** Applies the conditions now. Called on begin play and on every change; the editor shows the build's own light. */
	void Apply();

	virtual void BeginPlay() override;
	virtual void Tick(float DeltaSeconds) override;

	/** Writes how wet the ground is and how full its hollows are. */
	void ApplyWater();
	virtual void EndPlay(const EEndPlayReason::Type Reason) override;

private:
	void ReadConditionsFile();
	void ReadControlPort();
	void RefreshShadows(float DeltaSeconds);
	/** Opens the camera up under trees or a roof, by how much of the sky overhead is shut out. */
	void OpenInShade(float DeltaSeconds);

	/** Where the viewer was when shadows were last drawn afresh, and the seconds until they are due again. */
	FVector ShadowsFrom = FVector(UE_BIG_NUMBER);
	float ShadowsDue = 0, ShadowsDueAgain = 0;
	/** Exposure for open ground and how far it may open, as last set; and the share of the sky shut out above the camera. */
	double OpenGroundEv = 0, ShadeAllowed = 0;
	float SkyShut = 0, SkyShutNow = 0, SkyCheckDue = 0;
	bool bSunNudged = false;

	/** Listens on this machine only for conditions sent as text, when the game is started with -EnvGenControl=PORT. */
	class FSocket* ControlSocket = nullptr;
	/** The project's own r.Nanite.MaxPixelsPerEdge, put back when play ends; 0 until it has been read. */
	float NaniteDetail = 0;

	UPROPERTY(Transient)
	TObjectPtr<UMaterialInstanceDynamic> CloudMaterial;

	FString ConditionsFile;
	FDateTime ConditionsFileStamp;
	float SinceFileCheck = 0;
	/** The sun's strength above the atmosphere as the level build set it; cloud and night scale from this. */
};
