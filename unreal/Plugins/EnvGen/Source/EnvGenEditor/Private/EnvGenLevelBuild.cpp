#include "EnvGenLevelBuild.h"
#include "EnvGenDryland.h"
#include "EnvGenPavingWear.h"
#include "EnvGenPaths.h"
#include "EnvGenWeather.h"
#include "EnvGenAtmosphere.h"
#include "EnvGenContext.h"
#include "EnvGenStreetscape.h"
#include "EnvGenArchitecture.h"

#include "AssetRegistry/AssetRegistryModule.h"
#include "Components/InstancedSkinnedMeshComponent.h"
#include "Components/InstancedStaticMeshComponent.h"
#include "Components/StaticMeshComponent.h"
#include "Dom/JsonObject.h"
#include "Engine/SkinnedAsset.h"
#include "Engine/StaticMesh.h"
#include "Engine/StaticMeshActor.h"
#include "Engine/StaticMesh.h"
#include "Engine/Texture2D.h"
#include "Engine/World.h"
#include "EnvGenGameMode.h"
#include "EnvGenEnvironment.h"
#include "EnvGenTracks.h"
#include "Engine/TextureRenderTarget2D.h"
#include "EnvGenSiteInfo.h"
#include "FileHelpers.h"
#include "GameFramework/PlayerStart.h"
#include "GameFramework/WorldSettings.h"
#include "HAL/FileManager.h"
#include "IImageWrapper.h"
#include "IImageWrapperModule.h"
#include "Landscape.h"
#include "LandscapeComponent.h"
#include "LandscapeGrassType.h"
#include "LandscapeEdit.h"
#include "LandscapeInfo.h"
#include "LandscapeLayerInfoObject.h"
#include "LandscapeProxy.h"
#include "MaterialEditingLibrary.h"
#include "Materials/Material.h"
#include "Materials/MaterialExpressionAdd.h"
#include "Materials/MaterialExpressionAppendVector.h"
#include "Materials/MaterialExpressionCameraPositionWS.h"
#include "Materials/MaterialExpressionCollectionParameter.h"
#include "Materials/MaterialParameterCollection.h"
#include "Materials/MaterialExpressionDistance.h"
#include "Materials/MaterialExpressionEyeAdaptation.h"
#include "Materials/MaterialExpressionSaturate.h"
#include "Materials/MaterialExpressionSubtract.h"
#include "Materials/MaterialExpressionTransformPosition.h"
#include "Materials/MaterialExpressionTransform.h"
#include "Materials/MaterialExpressionComponentMask.h"
#include "Materials/MaterialExpressionConstant.h"
#include "Materials/MaterialExpressionConstant3Vector.h"
#include "Materials/MaterialExpressionCustom.h"
#include "Materials/MaterialExpressionDivide.h"
#include "Materials/MaterialExpressionLandscapeLayerBlend.h"
#include "Materials/MaterialExpressionLandscapeGrassOutput.h"
#include "Materials/MaterialExpressionLandscapeLayerCoords.h"
#include "Materials/MaterialExpressionLandscapeLayerSample.h"
#include "Materials/MaterialExpressionLinearInterpolate.h"
#include "Materials/MaterialExpressionMultiply.h"
#include "Materials/MaterialExpressionMin.h"
#include "Materials/MaterialExpressionOneMinus.h"
#include "Materials/MaterialExpressionAbs.h"
#include "Materials/MaterialExpressionFloor.h"
#include "Materials/MaterialExpressionObjectPositionWS.h"
#include "Materials/MaterialExpressionPerInstanceRandom.h"
#include "Materials/MaterialExpressionPower.h"
#include "Materials/MaterialExpressionSmoothStep.h"
#include "Materials/MaterialExpressionVertexColor.h"
#include "Materials/MaterialExpressionVertexInterpolator.h"
#include "Materials/MaterialExpressionWorldPosition.h"
#include "Materials/MaterialExpressionVertexNormalWS.h"
#include "Materials/MaterialExpressionTextureCoordinate.h"
#include "Materials/MaterialExpressionTextureObject.h"
#include "Materials/MaterialExpressionTime.h"
#include "PhysicsEngine/BodySetup.h"
#include "StaticMeshCompiler.h"
#include "Materials/MaterialExpressionTextureSample.h"
#include "MeshDescription.h"
#include "Misc/CommandLine.h"
#include "Misc/FileHelper.h"
#include "RHIGlobals.h"
#include "Misc/PackageName.h"
#include "Misc/Parse.h"
#include "Misc/Paths.h"
#include "Misc/SecureHash.h"
#include "Modules/ModuleManager.h"
#include "Serialization/JsonReader.h"
#include "Serialization/JsonSerializer.h"
#include "Serialization/JsonWriter.h"
#include "StaticMeshAttributes.h"
#include "UObject/Package.h"
#include "UObject/UObjectIterator.h"

DEFINE_LOG_CATEGORY_STATIC(LogEnvGen, Log, All);

FString& EnvGenGeneratedPath()
{
	static FString Path = TEXT("/Game/EnvGen/Generated");
	return Path;
}

bool& EnvGenTileOnly()
{
	static bool bTileOnly = false;
	return bTileOnly;
}

namespace
{
	const TCHAR* OwnedPath = TEXT("/Game/EnvGen/");
	const TCHAR* DefaultMapPath = TEXT("/Game/EnvGen/Maps/Site");
	const FName GrassLayer(TEXT("grass"));
	const FName PavedLayer(TEXT("paved"));
	const FName SoilLayer(TEXT("soil"));
	constexpr int32 DetailPixels = 256;
	// A class edge between two weightmap vertices is a straight ramp, which at the camera's distance reads as a blur
	// several metres wide. The material cuts the ramp to this fraction either side of 0.5 and lets the relief map
	// move the cut a little: a look, not a measurement. Grass blades stand where the grass weight passes one half,
	// so a wider cut leaves a band of bare grass-coloured ground between the last blade and the paving.
	constexpr float EdgeSharpness = 0.04f;
	constexpr float ReliefInfluence = 0.08f;
	constexpr float EdgeUnderBlades = 0.22f;
	// How far a traced surface point may sit from the height the manifest says it should have.
	constexpr double SurfaceToleranceCm = 5.0;
	// The engine merges Landscape edit layers over several frames after an import.
	constexpr int32 MinMergeFrames = 10;
	constexpr float MergeTimeoutSeconds = 300;
	// How far a merged layer weight may sit from the imported one, out of 255.
	constexpr int32 WeightTolerance = 2;
	// How many trees, spread through the inventory, the build traces down onto to check their collision.
	constexpr int32 TreeChecks = 25;
	// The ground beyond the outermost surface: a flat plane this wide, this far under that surface's lowest point.
	constexpr double HorizonSizeCm = 9.0e6; // the engine does not draw a plane of 100 km or more
	constexpr double HorizonSinkCm = 100;
	// Where the build checks the surface and the layer weights: fractions of the tile along north and east, spread unevenly.
	const double CheckPoints[][2] = {{0.5, 0.5}, {0.1, 0.2}, {0.9, 0.2}, {0.15, 0.85}, {0.8, 0.9}, {0.33, 0.61}, {0.72, 0.41}, {0.05, 0.5}, {0.5, 0.95}};


	/** A scanned ground material for one class: four maps and how much ground one repeat covers. */
	struct FScan
	{
		double SizeCm = 0;
		int32 Width = 0, Height = 0;
		TArray64<uint8> Colour, Normal, Rough, Relief;
		FLinearColor MeanColour = FLinearColor::Black;
	};

	/** One surface class: its weightmap, indexed like the heightmap. */
	struct FLayer
	{
		FName Name;
		// The scan in materials.json that this class wears; its own name unless the manifest names another.
		FName Wears;
		FString File;
		TArray64<uint8> Weights;
		ULandscapeLayerInfoObject* Info = nullptr;
		FScan Scan;
		// The class's average photo colour in linear light, from the manifest.
		FLinearColor MeanColour = FLinearColor::Gray;
		TOptional<FLinearColor> OrthoMean;
		UTexture2D* Colour = nullptr;
		UTexture2D* Normal = nullptr;
		UTexture2D* Rough = nullptr;
		UTexture2D* Relief = nullptr;
	};

	/** A Landscape vertex where the manifest says what each class weighs, worked out from the weightmaps by position. */
	struct FCheckPoint
	{
		int32 East = 0;
		int32 North = 0;
		TMap<FName, int32> Weights;
	};

	/** One Landscape to import: the detailed tile, or the coarse surround. */
	struct FSurface
	{
		FString HeightmapFile;
		FString ColourFile;
		int32 Vertices = 0;
		int32 SectionQuads = 0;
		int32 SectionsPerComponent = 0;
		FVector LocationCm = FVector::ZeroVector;
		FVector Scale = FVector::OneVector;
	};

	struct FNearSectionPrior
	{
		FVector2f TipTwistMagnitudeRad, CupDepthHalfWidth;
	};

	struct FBentBladeShape
	{
		FVector2f PeakHeightFactor, SpanHeightRatio, Arch;
		TOptional<FNearSectionPrior> Section;
	};

	/** One kind of tuft, from the manifest's `turf`: its size, how many per 100 square metres, and how far out it is drawn. */
	struct FTuftVariety
	{
		FName Name;
		int32 Blades = 0;
		float RadiusCm = 0, HeightMinCm = 0, HeightMaxCm = 0, WidthMinCm = 0, WidthMaxCm = 0, DensityPer100M2 = 0, ScaleMin = 1, ScaleMax = 1;
		int32 StartCullCm = 0, EndCullCm = 0;
		// The tuft grows in from nothing to full size between these distances from the camera; both 0 for always full.
		float AppearFromCm = 0, AppearFullCm = 0;
		bool bCastsShadow = true;
		TOptional<FBentBladeShape> BentShape;
	};

	struct FTurf
	{
		TArray<FTuftVariety> Varieties;
		FString GrowthFile;
		float RootShade = 1, TipShade = 1;
		// What a single blade's colour is, as multipliers of the ground's colour under it, each as likely as the next:
		// measured with the grain. One white entry when the build has no grain.
		TArray<FLinearColor> BladeColours;
		FString ConditionFile, ColourConditionFile, NearConditionFile;
		TMap<FString, FString> ControlSha1;
		int32 ControlPixels = 0;
		TArray<FLinearColor> FieldGreen, FieldDry;
		TArray<FVector3f> FieldMix;
		FLinearColor FieldSoil;
		bool bSoilCandidateIsBareSoil = true;
		float CalibrationFadeStartCm = 0, CalibrationFadeEndCm = 0;
		float DryTuftMinCm = 0, DryTuftMaxCm = 0;
		float LawnRepeatCm = 100, DryHeightRatio = 1, EdgeMowingHeightRatio = 1;
		int32 LawnPixelsPerM = 512, LawnLeavesPerM2 = 16000;
		TOptional<float> LawnPaletteLeafShare;
		float GrazingViewSineStart = 0, GrazingViewSineEnd = 0;
	};

	/** One tree of the inventory: where it stands from the tile centre, and its measured size. */
	struct FTree
	{
		double EastM = 0, NorthM = 0, HeightM = 0, CrownRadiusM = 0, YawDeg = 0;
		// From the species' inventory records; without them the trunk and crown have no collision.
		double TrunkDiameterM = 0, CrownRatio = 0, VisualCrownScale = 1;
		FName Kind;
		// Where the pipeline already stood it on ground other than the tile's.
		TOptional<double> FootCm;
	};

	/** One building of the inventory: its footprint rings in metres from the tile centre, and what the pipeline measured. */
	struct FBuilding
	{
		double EastM = 0, NorthM = 0, HeightM = 0;
		FLinearColor RoofAlbedo = FLinearColor::Black;
		// Outer ring first, then holes; each point is (east, north). Triangles index the rings' points in order.
		TArray<TArray<FVector2D>> Rings;
		TArray<FIntVector> RoofTriangles;
		EnvGenArchitecture::FStyle Architecture;
		FVector2D RoofCheckPoint = FVector2D::ZeroVector;
		// Where the roof stands once placed, in centimetres, for the build's own check.
		double TopCm = 0;
		double TerrainLiftCm = 0;
	};

	/** A tree mesh the engine ships, with the size it has before scaling, read from its bounds. */
	struct FTreeMesh
	{
		FName Kind;
		USkinnedAsset* Asset = nullptr;
		double HeightCm = 0, RadiusCm = 0;
		UInstancedSkinnedMeshComponent* Instances = nullptr;
	};

	struct FManifest
	{
		FString Directory;
		// The tree inventory's file, when the build has one.
		FString TreesFile;
		// The building inventory's file, the albedo every wall has, and the roughness of walls and roofs.
		FString BuildingsFile;
		float WallAlbedo = 0.25f, RoofRoughness = 0.85f;
		// The photo's fine detail as a ratio to the macro colour: file, and how 8 bits map to a power of two.
		FString RatioFile;
		FString StreetscapeMaskFile;
		// How deep rain can stand, by place.
		// Where the beds of dry washes run, white in the bed; empty where the land is not dry.
		FString WashesFile;
		UTexture2D* Washes = nullptr;
		FString BasinsFile;
		double BasinsFullCm = 10;
		UTexture2D* Basins = nullptr;
		double RatioLog2Range = 1, RatioZero = 127;
		// The centimetre-scale grain of grass, measured from a survey orthophoto: file, how 8 bits map to a power of two,
		// and how much ground one repeat covers.
		FString GrainFile;
		double GrainLog2Range = 1, GrainZero = 127, GrainRepeatCm = 0, GrainSharpCm = 0, GrainNearShare = 1;
		// How each of red, green and blue goes with the grain's luminance, as a slope in logarithms: the grain's colour.
		FLinearColor GrainTint = FLinearColor(1, 1, 1);
		// The survey orthophoto's ratio at its own pixel size, one channel, where its footprint is: file, how 8 bits map to
		// a power of two, and where the file lies in the tile in metres from its south-west corner.
		FString ProcfillGrowthFile, ProcfillDebugFile;
		FString SurveyFile;
		bool bSurveyWeighted = false;
		double SurveyLog2Range = 1, SurveyZero = 127, SurveyWestM = 0, SurveySouthM = 0, SurveyEastM = 1, SurveyNorthM = 1;
		FString OrthoMasksFile, OrthoColourFile;
		FString FallbackWeightsFile;
		double OrthoWestM = 0, OrthoSouthM = 0, OrthoEastM = 1, OrthoNorthM = 1;
		bool bProcfillDebugView = false;
		bool bProcfillSurfaceOverride = false;
		FTurf Turf;
		FSurface Tile;
		TOptional<FSurface> Surround;
		FString GeometryColourFile;
		TArray<FLayer> Layers;
		// Scans without a weightmap: the stone that shows where paving has broken up, then concrete's skin and the stones in it.
		TArray<FLayer> Rubble;
		TArray<FCheckPoint> CheckPoints;
		FEnvGenLighting Lighting;
		// Photo colour in linear light times this is albedo; fitted to surfaces of known reflectance.
		float AlbedoScale = 0.5f;
		double TileSizeCm = 0;
		TSharedPtr<FJsonObject> Georeference;
		TSharedPtr<FJsonObject> StencilClasses;
	};

	FVector ReadVector(const TArray<TSharedPtr<FJsonValue>>& Values)
	{
		return FVector(Values[0]->AsNumber(), Values[1]->AsNumber(), Values[2]->AsNumber());
	}

	FSurface ReadSurface(const FJsonObject& Block, const FString& ColourFile)
	{
		FSurface Out;
		Out.HeightmapFile = Block.GetStringField(TEXT("heightmap"));
		Out.ColourFile = ColourFile;
		Out.Vertices = Block.GetIntegerField(TEXT("vertices"));
		Out.SectionQuads = Block.GetIntegerField(TEXT("section_quads"));
		Out.SectionsPerComponent = Block.GetIntegerField(TEXT("sections_per_component"));
		Out.LocationCm = ReadVector(Block.GetArrayField(TEXT("location_cm")));
		Out.Scale = ReadVector(Block.GetArrayField(TEXT("scale")));
		return Out;
	}

	bool LoadManifest(const FString& Path, FManifest& Out, FString& Error)
	{
		FString Text;
		TSharedPtr<FJsonObject> Root;
		if (!FFileHelper::LoadFileToString(Text, *Path) || !FJsonSerializer::Deserialize(TJsonReaderFactory<>::Create(Text), Root) || !Root)
		{
			Error = FString::Printf(TEXT("cannot read %s as JSON"), *Path);
			return false;
		}
		if (!FParse::Param(FCommandLine::Get(), TEXT("EnvGenInternalBuild")) &&
			(!Root->HasTypedField<EJson::Boolean>(TEXT("internal_only")) || Root->GetBoolField(TEXT("internal_only"))))
		{
			Error = TEXT("internal or unclassified manifest: rebuild from permitted sources, or pass -EnvGenInternalBuild for private work");
			return false;
		}
		const TSharedPtr<FJsonObject>* Landscape = nullptr;
		const TSharedPtr<FJsonObject>* Macro = nullptr;
		const TSharedPtr<FJsonObject>* Tile = nullptr;
		const TSharedPtr<FJsonObject>* Geo = nullptr;
		const TSharedPtr<FJsonObject>* Stencil = nullptr;
		const TSharedPtr<FJsonObject>* Surface = nullptr;
		const TArray<TSharedPtr<FJsonValue>>* Layers = nullptr;
		if (!Root->TryGetObjectField(TEXT("surface"), Surface) || !(*Surface)->TryGetArrayField(TEXT("layers"), Layers) || Layers->IsEmpty())
		{
			Error = TEXT("the manifest needs surface.layers, one weightmap per surface class");
			return false;
		}
		const TArray<TSharedPtr<FJsonValue>>* Points = nullptr;
		(*Surface)->TryGetStringField(TEXT("fallback_weights"), Out.FallbackWeightsFile);
		if (!(*Surface)->TryGetArrayField(TEXT("check_points"), Points) || Points->IsEmpty())
		{
			Error = TEXT("the manifest needs surface.check_points, where each class should be found");
			return false;
		}
		for (const TSharedPtr<FJsonValue>& Value : *Points)
		{
			FCheckPoint& Point = Out.CheckPoints.AddDefaulted_GetRef();
			Point.East = Value->AsObject()->GetIntegerField(TEXT("east"));
			Point.North = Value->AsObject()->GetIntegerField(TEXT("north"));
			for (const auto& Weight : Value->AsObject()->GetObjectField(TEXT("weights"))->Values)
			{
				Point.Weights.Add(FName(*Weight.Key), int32(Weight.Value->AsNumber()));
			}
		}
		for (const TSharedPtr<FJsonValue>& Value : *Layers)
		{
			FLayer& Layer = Out.Layers.AddDefaulted_GetRef();
			Layer.Name = FName(*Value->AsObject()->GetStringField(TEXT("name")));
			Layer.File = Value->AsObject()->GetStringField(TEXT("file"));
			FString Wears;
			if (Value->AsObject()->TryGetStringField(TEXT("scan"), Wears)) Layer.Wears = FName(*Wears);
			const TArray<TSharedPtr<FJsonValue>>* Mean = nullptr;
			if (Value->AsObject()->TryGetArrayField(TEXT("mean_linear_rgb"), Mean) && Mean->Num() == 3)
			{
				Layer.MeanColour = FLinearColor(float((*Mean)[0]->AsNumber()), float((*Mean)[1]->AsNumber()), float((*Mean)[2]->AsNumber()));
			}
			if (Layer.Name != GrassLayer && Layer.Name != PavedLayer && Layer.Name != SoilLayer)
			{
				Error = FString::Printf(TEXT("surface layer '%s' has no look in the ground material; known layers are grass, paved and soil"), *Layer.Name.ToString());
				return false;
			}
		}
		if (!Root->TryGetObjectField(TEXT("landscape"), Landscape) || !Root->TryGetObjectField(TEXT("ground_tone"), Macro) ||
			!Root->TryGetObjectField(TEXT("tile"), Tile) || !Root->TryGetObjectField(TEXT("georeference"), Geo) ||
			!Root->TryGetObjectField(TEXT("stencil_classes"), Stencil))
		{
			Error = TEXT("the manifest needs landscape, ground_tone, tile, georeference and stencil_classes");
			return false;
		}
		Out.Directory = FPaths::GetPath(Path);
		Out.Tile = ReadSurface(**Landscape, (*Macro)->GetStringField(TEXT("file")));
		(*Landscape)->TryGetStringField(TEXT("basins"), Out.BasinsFile);
		const TSharedPtr<FJsonObject>* Dry = nullptr;
		if (Root->TryGetObjectField(TEXT("dryland"), Dry)) Out.WashesFile = (*Dry)->GetStringField(TEXT("washes"));
		(*Landscape)->TryGetNumberField(TEXT("basins_full_cm"), Out.BasinsFullCm);
		const TSharedPtr<FJsonObject>* Context = nullptr;
		if (Root->TryGetObjectField(TEXT("context"), Context))
		{
			Out.Surround = ReadSurface(**Context, (*Context)->GetStringField(TEXT("colour")));
			(*Context)->TryGetStringField(TEXT("geometry_colour"), Out.GeometryColourFile);
		}
		Out.TileSizeCm = (*Tile)->GetNumberField(TEXT("size_m")) * 100;
		if (!FMath::IsFinite(Out.TileSizeCm) || Out.TileSizeCm <= 0
			|| !FMath::IsFinite(Out.Tile.Scale.X) || Out.Tile.Scale.X <= 0
			|| !FMath::IsFinite(Out.Tile.Scale.Y) || Out.Tile.Scale.Y <= 0)
		{
			Error = TEXT("tile size and horizontal terrain scale must be finite and positive");
			return false;
		}
		Out.Georeference = *Geo;
		Out.StencilClasses = *Stencil;
		const TSharedPtr<FJsonObject>* Albedo = nullptr;
		const TSharedPtr<FJsonObject>* Light = nullptr;
		if (!(*Surface)->TryGetObjectField(TEXT("albedo"), Albedo) || !Root->TryGetObjectField(TEXT("lighting"), Light))
		{
			Error = TEXT("the manifest needs surface.albedo and lighting");
			return false;
		}
		const TSharedPtr<FJsonObject>* Ratio = nullptr;
		if (Root->TryGetObjectField(TEXT("detail"), Ratio))
		{
			Out.RatioFile = (*Ratio)->GetStringField(TEXT("file"));
			Out.RatioLog2Range = (*Ratio)->GetNumberField(TEXT("log2_range"));
			Out.RatioZero = (*Ratio)->GetNumberField(TEXT("zero"));
		}
		const TSharedPtr<FJsonObject>* Procfill = nullptr;
		if (Root->TryGetObjectField(TEXT("procfill"), Procfill))
		{
			Out.ProcfillGrowthFile = (*Procfill)->GetStringField(TEXT("growth_file"));
			Out.ProcfillDebugFile = (*Procfill)->GetStringField(TEXT("debug_file"));
			(*Procfill)->TryGetBoolField(TEXT("debug_view"), Out.bProcfillDebugView);
			(*Procfill)->TryGetBoolField(TEXT("override_native_surface"), Out.bProcfillSurfaceOverride);
		}
		const TSharedPtr<FJsonObject>* Survey = nullptr;
		if (Root->TryGetObjectField(TEXT("survey_detail"), Survey) && (*Survey)->HasField(TEXT("file")))
		{
			Out.SurveyFile = (*Survey)->GetStringField(TEXT("file"));
			FString WeightChannel;
			if ((*Survey)->TryGetStringField(TEXT("weight_channel"), WeightChannel))
			{
				if (WeightChannel != TEXT("alpha"))
				{
					UE_LOG(LogEnvGen, Error, TEXT("unsupported survey detail weight channel: %s"), *WeightChannel);
					return false;
				}
				Out.bSurveyWeighted = true;
			}
			Out.SurveyLog2Range = (*Survey)->GetNumberField(TEXT("log2_range"));
			Out.SurveyZero = (*Survey)->GetNumberField(TEXT("zero"));
			Out.SurveyWestM = (*Survey)->GetNumberField(TEXT("west_m"));
			Out.SurveySouthM = (*Survey)->GetNumberField(TEXT("south_m"));
			Out.SurveyEastM = (*Survey)->GetNumberField(TEXT("east_extent_m"));
			Out.SurveyNorthM = (*Survey)->GetNumberField(TEXT("north_extent_m"));
		}
		const TSharedPtr<FJsonObject>* Grain = nullptr;
		if (Root->TryGetObjectField(TEXT("grain"), Grain) && (*Grain)->HasField(TEXT("file")))
		{
			Out.GrainFile = (*Grain)->GetStringField(TEXT("file"));
			Out.GrainLog2Range = (*Grain)->GetNumberField(TEXT("log2_range"));
			Out.GrainZero = (*Grain)->GetNumberField(TEXT("zero"));
			Out.GrainRepeatCm = (*Grain)->GetNumberField(TEXT("repeat_m")) * 100;
			Out.GrainSharpCm = (*Grain)->GetNumberField(TEXT("sharp_distance_m")) * 100;
			Out.GrainNearShare = (*Grain)->GetNumberField(TEXT("near_share"));
			const TArray<TSharedPtr<FJsonValue>>& Tint = (*Grain)->GetArrayField(TEXT("tint"));
			Out.GrainTint = FLinearColor(float(Tint[0]->AsNumber()), float(Tint[1]->AsNumber()), float(Tint[2]->AsNumber()));
			for (const TSharedPtr<FJsonValue>& Value : (*Grain)->GetArrayField(TEXT("blade_colours")))
			{
				const TArray<TSharedPtr<FJsonValue>>& Colour = Value->AsArray();
				Out.Turf.BladeColours.Add(FLinearColor(float(Colour[0]->AsNumber()), float(Colour[1]->AsNumber()), float(Colour[2]->AsNumber())));
			}
		}
		const TSharedPtr<FJsonObject>* Turf = nullptr;
		const TSharedPtr<FJsonObject>* Ortho = nullptr;
		if (Root->TryGetObjectField(TEXT("orthophoto"), Ortho) && (*Ortho)->HasField(TEXT("file")))
		{
			Out.OrthoMasksFile = (*Ortho)->GetStringField(TEXT("file"));
			Out.OrthoColourFile = (*Ortho)->GetStringField(TEXT("colour"));
			Out.OrthoWestM = (*Ortho)->GetNumberField(TEXT("west_m"));
			Out.OrthoSouthM = (*Ortho)->GetNumberField(TEXT("south_m"));
			Out.OrthoEastM = (*Ortho)->GetNumberField(TEXT("east_extent_m"));
			Out.OrthoNorthM = (*Ortho)->GetNumberField(TEXT("north_extent_m"));
			const TSharedPtr<FJsonObject>* Means = nullptr;
			if ((*Ortho)->TryGetObjectField(TEXT("mean_linear_rgb"), Means))
			{
				for (FLayer& Layer : Out.Layers)
				{
					const TArray<TSharedPtr<FJsonValue>>* Mean = nullptr;
					if ((*Means)->TryGetArrayField(Layer.Name.ToString(), Mean) && Mean->Num() == 3)
					{
						Layer.OrthoMean = FLinearColor(float((*Mean)[0]->AsNumber()), float((*Mean)[1]->AsNumber()), float((*Mean)[2]->AsNumber()));
					}
				}
			}
		}
		if (Root->TryGetObjectField(TEXT("turf"), Turf))
		{
			bool bValidControlHashes = false;
			const TSharedPtr<FJsonObject>* Growth = nullptr;
			if ((*Turf)->TryGetObjectField(TEXT("growth"), Growth))
			{
				(*Growth)->TryGetStringField(TEXT("file"), Out.Turf.GrowthFile);
				(*Growth)->TryGetStringField(TEXT("condition_file"), Out.Turf.ConditionFile);
				const TSharedPtr<FJsonObject>* Colour = nullptr;
				FString Format;
				if ((*Growth)->TryGetObjectField(TEXT("colour_condition"), Colour) &&
					(*Colour)->TryGetStringField(TEXT("format"), Format) && Format == TEXT("nearest-grass-colour-rg-v1"))
				{
					(*Colour)->TryGetStringField(TEXT("file"), Out.Turf.ColourConditionFile);
				}
				const TSharedPtr<FJsonObject>* Near = nullptr;
				if ((*Growth)->TryGetObjectField(TEXT("near_condition"), Near) &&
					(*Near)->TryGetStringField(TEXT("format"), Format) && Format == TEXT("nearest-grass-physical-rg-v1"))
				{
					(*Near)->TryGetStringField(TEXT("file"), Out.Turf.NearConditionFile);
				}
				double Pixels = 0;
				if ((*Growth)->TryGetNumberField(TEXT("pixels"), Pixels) && Pixels > 0 && Pixels <= MAX_int32 && double(int32(Pixels)) == Pixels)
					Out.Turf.ControlPixels = int32(Pixels);
				const TSharedPtr<FJsonObject>* Hashes = nullptr;
				if ((*Growth)->TryGetObjectField(TEXT("control_sha1"), Hashes))
				{
					bValidControlHashes = (*Hashes)->Values.Num() == 4;
					for (const auto& Entry : (*Hashes)->Values)
					{
						FString Hash;
						if (Entry.Value->TryGetString(Hash)) Out.Turf.ControlSha1.Add(FString(*Entry.Key), Hash);
						else bValidControlHashes = false;
					}
				}
			}
			const TSharedPtr<FJsonObject>* Calibration = nullptr;
			if ((*Turf)->TryGetObjectField(TEXT("field_calibration"), Calibration))
			{
				bool bValidControls = bValidControlHashes && Out.Turf.ControlPixels > 0;
				TSet<FString> ControlFiles;
				for (const FString& Name : {Out.Turf.GrowthFile, Out.Turf.ConditionFile, Out.Turf.ColourConditionFile, Out.Turf.NearConditionFile})
				{
					bValidControls &= !Name.IsEmpty() && !ControlFiles.Contains(Name) && Out.Turf.ControlSha1.Contains(Name);
					ControlFiles.Add(Name);
				}
				if (!bValidControls)
				{
					Error = TEXT("field calibration requires matching growth and condition controls; rebuild the pipeline");
					return false;
				}
				const auto Numbers = [](const TSharedPtr<FJsonObject>& Object, const TCHAR* Name, int32 Count, TArray<float>& Values)
				{
					const TArray<TSharedPtr<FJsonValue>>* Array = nullptr;
					if (!Object.IsValid() || !Object->TryGetArrayField(Name, Array) || Array->Num() != Count) return false;
					Values.Reset();
					for (const TSharedPtr<FJsonValue>& Value : *Array)
					{
						if (!Value.IsValid() || Value->Type != EJson::Number || !FMath::IsFinite(Value->AsNumber())) return false;
						Values.Add(float(Value->AsNumber()));
					}
					return true;
				};
				TArray<float> Values;
				const auto Colour = [&Values]() { return FLinearColor(Values[0], Values[1], Values[2]); };
				if (!Numbers(*Calibration, TEXT("soil"), 3, Values))
				{
					Error = TEXT("field calibration soil requires three finite numbers");
					return false;
				}
				const FLinearColor Soil = Colour();
				(*Calibration)->TryGetBoolField(TEXT("soil_candidate_is_bare_soil"), Out.Turf.bSoilCandidateIsBareSoil);
				const TSharedPtr<FJsonObject>* Surfaces = nullptr;
				if (!(*Calibration)->TryGetObjectField(TEXT("surfaces"), Surfaces))
				{
					Error = TEXT("field calibration requires surfaces");
					return false;
				}
				for (const TCHAR* Name : {TEXT("maintained"), TEXT("worn"), TEXT("edge")})
				{
					const TSharedPtr<FJsonObject>* Palette = nullptr;
					if (!(*Surfaces)->TryGetObjectField(Name, Palette))
					{
						Error = FString::Printf(TEXT("field calibration requires the %s surface"), Name);
						return false;
					}
					if (!Numbers(*Palette, TEXT("green"), 3, Values))
					{
						Error = FString::Printf(TEXT("field calibration %s green requires three finite numbers"), Name);
						return false;
					}
					Out.Turf.FieldGreen.Add(Colour());
					if (!Numbers(*Palette, TEXT("dry"), 3, Values))
					{
						Error = FString::Printf(TEXT("field calibration %s dry requires three finite numbers"), Name);
						return false;
					}
					Out.Turf.FieldDry.Add(Colour());
					if (!Numbers(*Palette, TEXT("mix"), 3, Values))
					{
						Error = FString::Printf(TEXT("field calibration %s mix requires three finite numbers"), Name);
						return false;
					}
					Out.Turf.FieldMix.Add(FVector3f(Values[0], Values[1], Values[2]));
					Out.Turf.FieldSoil = Soil;
				}
				if (!Numbers(*Calibration, TEXT("fade_cm"), 2, Values))
				{
					Error = TEXT("field calibration fade_cm requires two finite numbers");
					return false;
				}
				Out.Turf.CalibrationFadeStartCm = Values[0];
				Out.Turf.CalibrationFadeEndCm = Values[1];
				const TArray<TSharedPtr<FJsonValue>>& TuftSize = (*Calibration)->GetArrayField(TEXT("dry_tuft_diameter_m"));
				if (TuftSize.Num() != 2)
				{
					Error = TEXT("dry_tuft_diameter_m requires two ordered positive diameters");
					return false;
				}
				Out.Turf.DryTuftMinCm = float(TuftSize[0]->AsNumber() * 100);
				Out.Turf.DryTuftMaxCm = float(TuftSize[1]->AsNumber() * 100);
			}
			const TSharedPtr<FJsonObject>* Response = nullptr;
			if ((*Turf)->TryGetObjectField(TEXT("canopy_response"), Response))
			{
				Out.Turf.LawnRepeatCm = float((*Response)->GetNumberField(TEXT("lawn_repeat_cm")));
				Out.Turf.LawnPixelsPerM = (*Response)->GetIntegerField(TEXT("lawn_pixels_per_m"));
				Out.Turf.LawnLeavesPerM2 = (*Response)->GetIntegerField(TEXT("lawn_leaves_per_m2"));
				if (Out.Turf.LawnPixelsPerM <= 0 || Out.Turf.LawnLeavesPerM2 < 0 || !FMath::IsFinite(Out.Turf.LawnRepeatCm)
					|| FMath::RoundToInt(Out.Turf.LawnRepeatCm / 100 * Out.Turf.LawnPixelsPerM) <= 0)
				{
					Error = TEXT("canopy_response requires a positive lawn texture size and nonnegative leaf density");
					return false;
				}
				const TSharedPtr<FJsonValue> LeafShare = (*Response)->TryGetField(TEXT("lawn_palette_leaf_share"));
				if (LeafShare.IsValid())
				{
					if (LeafShare->Type != EJson::Number)
					{
						Error = TEXT("lawn_palette_leaf_share must be a number");
						return false;
					}
					const double Value = LeafShare->AsNumber();
					if (!FMath::IsFinite(Value) || Value < 0 || Value > 1)
					{
						Error = TEXT("lawn_palette_leaf_share must be finite and between zero and one");
						return false;
					}
					Out.Turf.LawnPaletteLeafShare = float(Value);
				}
				Out.Turf.DryHeightRatio = float((*Response)->GetNumberField(TEXT("dry_height_ratio")));
				Out.Turf.EdgeMowingHeightRatio = float((*Response)->GetNumberField(TEXT("edge_mowing_height_ratio")));
				if (!FMath::IsFinite(Out.Turf.DryHeightRatio) || Out.Turf.DryHeightRatio < 0 || Out.Turf.DryHeightRatio > 1
					|| !FMath::IsFinite(Out.Turf.EdgeMowingHeightRatio) || Out.Turf.EdgeMowingHeightRatio < 0 || Out.Turf.EdgeMowingHeightRatio > 1)
				{
					Error = TEXT("canopy height ratios must be finite and between zero and one");
					return false;
				}
				const TArray<TSharedPtr<FJsonValue>>* ViewSines = nullptr;
				if ((*Response)->TryGetArrayField(TEXT("grazing_view_sine_range"), ViewSines))
				{
					if (ViewSines->Num() != 2 || (*ViewSines)[0]->Type != EJson::Number || (*ViewSines)[1]->Type != EJson::Number)
					{
						Error = TEXT("grazing_view_sine_range requires two numeric sines");
						return false;
					}
					Out.Turf.GrazingViewSineStart = float((*ViewSines)[0]->AsNumber());
					Out.Turf.GrazingViewSineEnd = float((*ViewSines)[1]->AsNumber());
					if (!FMath::IsFinite(Out.Turf.GrazingViewSineStart) || !FMath::IsFinite(Out.Turf.GrazingViewSineEnd)
						|| Out.Turf.GrazingViewSineStart < 0 || Out.Turf.GrazingViewSineEnd <= Out.Turf.GrazingViewSineStart || Out.Turf.GrazingViewSineEnd > 1)
					{
						Error = TEXT("grazing_view_sine_range requires 0 <= start < end <= 1");
						return false;
					}
				}
			}
			if (!Out.Turf.FieldGreen.IsEmpty())
			{
				if (!FMath::IsFinite(Out.Turf.DryTuftMinCm) || !FMath::IsFinite(Out.Turf.DryTuftMaxCm) || !FMath::IsFinite(Out.Turf.LawnRepeatCm)
					|| Out.Turf.DryTuftMinCm <= 0 || Out.Turf.DryTuftMaxCm < Out.Turf.DryTuftMinCm || Out.Turf.DryTuftMaxCm > Out.Turf.LawnRepeatCm)
				{
					Error = TEXT("dry tuft diameters must be finite, positive, ordered, and fit within the lawn repeat");
					return false;
				}
			}
			Out.Turf.RootShade = float((*Turf)->GetNumberField(TEXT("root_shade")));
			Out.Turf.TipShade = float((*Turf)->GetNumberField(TEXT("tip_shade")));
			for (const TSharedPtr<FJsonValue>& Value : (*Turf)->GetArrayField(TEXT("varieties")))
			{
				const TSharedPtr<FJsonObject> Item = Value->AsObject();
				FTuftVariety& Variety = Out.Turf.Varieties.AddDefaulted_GetRef();
				Variety.Name = FName(*Item->GetStringField(TEXT("name")));
				Variety.Blades = Item->GetIntegerField(TEXT("blades"));
				Variety.RadiusCm = float(Item->GetNumberField(TEXT("radius_cm")));
				Variety.HeightMinCm = float(Item->GetArrayField(TEXT("height_cm"))[0]->AsNumber());
				Variety.HeightMaxCm = float(Item->GetArrayField(TEXT("height_cm"))[1]->AsNumber());
				Variety.WidthMinCm = float(Item->GetArrayField(TEXT("blade_width_cm"))[0]->AsNumber());
				Variety.WidthMaxCm = float(Item->GetArrayField(TEXT("blade_width_cm"))[1]->AsNumber());
				Variety.DensityPer100M2 = float(Item->GetNumberField(TEXT("density_per_100m2")));
				Variety.ScaleMin = float(Item->GetArrayField(TEXT("scale"))[0]->AsNumber());
				Variety.ScaleMax = float(Item->GetArrayField(TEXT("scale"))[1]->AsNumber());
				Variety.AppearFromCm = float(Item->GetArrayField(TEXT("appear_cm"))[0]->AsNumber());
				Variety.AppearFullCm = float(Item->GetArrayField(TEXT("appear_cm"))[1]->AsNumber());
				Variety.StartCullCm = Item->GetIntegerField(TEXT("start_cull_cm"));
				Variety.EndCullCm = Item->GetIntegerField(TEXT("end_cull_cm"));
				Variety.bCastsShadow = Item->GetBoolField(TEXT("casts_shadow"));
				if (Variety.Name == FName(TEXT("near")))
				{
					const double PlacementPadUv = (Out.Tile.Scale.X + double(Variety.RadiusCm) * Variety.ScaleMax) / Out.TileSizeCm;
					if (Variety.Blades <= 0 || Variety.StartCullCm < 0 || Variety.EndCullCm <= Variety.StartCullCm
						|| !FMath::IsFinite(Variety.RadiusCm) || Variety.RadiusCm < 0
						|| !FMath::IsFinite(Variety.ScaleMin) || Variety.ScaleMin <= 0
						|| !FMath::IsFinite(Variety.ScaleMax) || Variety.ScaleMax < Variety.ScaleMin
						|| !FMath::IsFinite(Variety.HeightMinCm) || Variety.HeightMinCm <= 0 || !FMath::IsFinite(Variety.HeightMaxCm) || Variety.HeightMaxCm < Variety.HeightMinCm
						|| !FMath::IsFinite(Variety.WidthMinCm) || Variety.WidthMinCm <= 0 || !FMath::IsFinite(Variety.WidthMaxCm) || Variety.WidthMaxCm < Variety.WidthMinCm
						|| !FMath::IsFinite(PlacementPadUv) || PlacementPadUv <= 0)
					{
						Error = TEXT("near blades and dimensions must be finite and positive, with ordered cull distances, nonnegative radius and finite placement padding");
						return false;
					}
				}
				if (Item->HasField(TEXT("blade_shape")))
				{
					const TSharedPtr<FJsonObject>* Shape = nullptr;
					if (Variety.Name != FName(TEXT("near")) || !Item->TryGetObjectField(TEXT("blade_shape"), Shape)
						|| (*Shape)->GetStringField(TEXT("kind")) != TEXT("bent"))
					{
						Error = TEXT("blade_shape requires the near variety and kind bent");
						return false;
					}
					FBentBladeShape Bent;
					const auto Range = [&](const TCHAR* Key, FVector2f& OutRange, double Maximum, bool bZeroAllowed)
					{
						const TArray<TSharedPtr<FJsonValue>>* Values = nullptr;
						if (!(*Shape)->TryGetArrayField(Key, Values) || Values->Num() != 2
							|| (*Values)[0]->Type != EJson::Number || (*Values)[1]->Type != EJson::Number) return false;
						const double MinimumValue = (*Values)[0]->AsNumber(), MaximumValue = (*Values)[1]->AsNumber();
						if (!FMath::IsFinite(MinimumValue) || !FMath::IsFinite(MaximumValue)
							|| (bZeroAllowed ? MinimumValue < 0 : MinimumValue <= 0) || MaximumValue < MinimumValue || MaximumValue > Maximum) return false;
						OutRange = FVector2f(float(MinimumValue), float(MaximumValue));
						return FMath::IsFinite(OutRange.X) && FMath::IsFinite(OutRange.Y) && (bZeroAllowed || OutRange.X > 0);
					};
					if (!Range(TEXT("peak_height_factor"), Bent.PeakHeightFactor, 1, false)
						|| !Range(TEXT("span_height_ratio"), Bent.SpanHeightRatio, 3, false)
						|| !Range(TEXT("arch"), Bent.Arch, 2, true)
						|| (double(Variety.RadiusCm) + 10 * double(Variety.HeightMaxCm) + Variety.WidthMaxCm + 10) * FMath::Max(1.f, Variety.ScaleMax) > Out.TileSizeCm)
					{
						Error = TEXT("bent blade ranges must be finite and ordered, with peak factors in (0,1], span ratios in (0,3], arch in [0,2], and positive tuft dimensions fitting the tile");
						return false;
					}
					if ((*Shape)->HasField(TEXT("tip_twist_magnitude_deg")) || (*Shape)->HasField(TEXT("cup_depth_half_width")))
					{
						FNearSectionPrior Section;
						FVector2f TwistDeg;
						if (!Range(TEXT("tip_twist_magnitude_deg"), TwistDeg, 90, true)
								|| !Range(TEXT("cup_depth_half_width"), Section.CupDepthHalfWidth, 0.4, true))
						{
							Error = TEXT("near section requires both finite ordered ranges: tip_twist_magnitude_deg in [0,90] and cup_depth_half_width in [0,0.4]");
							return false;
						}
						Section.TipTwistMagnitudeRad = FVector2f(FMath::DegreesToRadians(TwistDeg.X), FMath::DegreesToRadians(TwistDeg.Y));
						Bent.Section = Section;
					}
					Variety.BentShape = Bent;
				}
			}
		}
		const TSharedPtr<FJsonObject>* Trees = nullptr;
		if (Root->TryGetObjectField(TEXT("trees"), Trees))
		{
			Out.TreesFile = (*Trees)->GetStringField(TEXT("file"));
		}
		const TSharedPtr<FJsonObject>* Streetscape = nullptr;
		if (Root->TryGetObjectField(TEXT("streetscape"), Streetscape))
		{
			if (!(*Streetscape)->TryGetStringField(TEXT("grass_mask"), Out.StreetscapeMaskFile) || Out.StreetscapeMaskFile != TEXT("streetscape_grass.png"))
			{
				Error = TEXT("streetscape grass_mask must be the exporter's streetscape_grass.png");
				return false;
			}
		}
		const TSharedPtr<FJsonObject>* Buildings = nullptr;
		if (Root->TryGetObjectField(TEXT("buildings"), Buildings))
		{
			Out.BuildingsFile = (*Buildings)->GetStringField(TEXT("file"));
			Out.WallAlbedo = float((*Buildings)->GetNumberField(TEXT("wall_albedo")));
			Out.RoofRoughness = float((*Buildings)->GetNumberField(TEXT("roof_roughness")));
		}
		Out.AlbedoScale = float((*Albedo)->GetNumberField(TEXT("scale")));
		Out.Lighting.GridAzimuthDeg = (*Light)->GetNumberField(TEXT("grid_azimuth_deg"));
		Out.Lighting.ElevationDeg = (*Light)->GetNumberField(TEXT("elevation_deg"));
		Out.Lighting.SunLux = (*Light)->GetNumberField(TEXT("sun_lux"));
		Out.Lighting.ExposureEv100 = (*Light)->GetNumberField(TEXT("exposure_ev100"));
		FString Day, SolarTime;
		FDateTime Parsed;
		if ((*Light)->TryGetStringField(TEXT("date"), Day) && FDateTime::ParseIso8601(*Day, Parsed))
		{
			Out.Lighting.DayOfYear = FMath::Clamp(Parsed.GetDayOfYear(), 1, 365);
		}
		FString Hours, Minutes;
		if ((*Light)->TryGetStringField(TEXT("solar_time"), SolarTime) && SolarTime.Split(TEXT(":"), &Hours, &Minutes))
		{
			Out.Lighting.SolarTimeHours = FCString::Atod(*Hours) + FCString::Atod(*Minutes) / 60.0;
		}
		return true;
	}

	bool DecodeImageBytes(const TArray64<uint8>& Compressed, ERGBFormat Format, int32 BitDepth, TArray64<uint8>& Raw, int32& Width, int32& Height, EImageFormat Container)
	{
		IImageWrapperModule& Module = FModuleManager::LoadModuleChecked<IImageWrapperModule>(TEXT("ImageWrapper"));
		const TSharedPtr<IImageWrapper> Wrapper = Module.CreateImageWrapper(Container);
		if (!Wrapper || !Wrapper->SetCompressed(Compressed.GetData(), Compressed.Num()) || !Wrapper->GetRaw(Format, BitDepth, Raw))
		{
			return false;
		}
		Width = Wrapper->GetWidth();
		Height = Wrapper->GetHeight();
		return true;
	}

	bool DecodePng(const FString& Path, ERGBFormat Format, int32 BitDepth, TArray64<uint8>& Raw, int32& Width, int32& Height, EImageFormat Container = EImageFormat::PNG)
	{
		TArray64<uint8> Compressed;
		return FFileHelper::LoadFileToArray(Compressed, *Path) && DecodeImageBytes(Compressed, Format, BitDepth, Raw, Width, Height, Container);
	}

	/**
	 * Read each class's scanned material from the directory fetch-materials.ps1 filled: four JPEG maps, and the
	 * size of ground one repeat covers from materials.json. The normal map is OpenGL style and the engine reads
	 * DirectX style, so its green channel is flipped. Also measures the scan's mean colour in linear light, which
	 * the material divides out so the scan adds structure and never shifts the colour the evidence set.
	 */
	bool LoadScans(const FString& Directory, TArray<FLayer>& Layers, FString& Error)
	{
		FString Text;
		TSharedPtr<FJsonObject> Root;
		if (Directory.IsEmpty() || !FFileHelper::LoadFileToString(Text, *(Directory / TEXT("materials.json"))) || !FJsonSerializer::Deserialize(TJsonReaderFactory<>::Create(Text), Root) || !Root)
		{
			Error = TEXT("pass -EnvGenMaterials=<directory filled by fetch-materials.ps1>");
			return false;
		}
		const TSharedPtr<FJsonObject>* Classes = nullptr;
		if (!Root->TryGetObjectField(TEXT("classes"), Classes))
		{
			Error = TEXT("materials.json has no classes");
			return false;
		}
		for (FLayer& Layer : Layers)
		{
			const TSharedPtr<FJsonObject>* Entry = nullptr;
			const FString Worn = (Layer.Wears.IsNone() ? Layer.Name : Layer.Wears).ToString();
			if (!(*Classes)->TryGetObjectField(Worn, Entry))
			{
				Error = FString::Printf(TEXT("materials.json has no scan for class '%s'"), *Worn);
				return false;
			}
			FScan& Scan = Layer.Scan;
			Scan.SizeCm = (*Entry)->GetNumberField(TEXT("size_cm"));
			int32 W = 0, H = 0, W2 = 0, H2 = 0, W3 = 0, H3 = 0, W4 = 0, H4 = 0;
			const FString Stem = Directory / Worn + TEXT("_");
			if (!DecodePng(Stem + TEXT("base_colour.jpg"), ERGBFormat::BGRA, 8, Scan.Colour, W, H, EImageFormat::JPEG) ||
				!DecodePng(Stem + TEXT("normal.jpg"), ERGBFormat::BGRA, 8, Scan.Normal, W2, H2, EImageFormat::JPEG) ||
				!DecodePng(Stem + TEXT("roughness.jpg"), ERGBFormat::Gray, 8, Scan.Rough, W3, H3, EImageFormat::JPEG) ||
				!DecodePng(Stem + TEXT("height.jpg"), ERGBFormat::Gray, 8, Scan.Relief, W4, H4, EImageFormat::JPEG))
			{
				Error = FString::Printf(TEXT("cannot decode the scan maps for '%s' in %s"), *Layer.Name.ToString(), *Directory);
				return false;
			}
			if (W != W2 || H != H2 || W != W3 || H != H3 || W != W4 || H != H4)
			{
				Error = FString::Printf(TEXT("the maps of '%s' differ in size"), *Layer.Name.ToString());
				return false;
			}
			Scan.Width = W;
			Scan.Height = H;
			FVector Sum = FVector::ZeroVector;
			const int64 Pixels = int64(W) * H;
			for (int64 Pixel = 0; Pixel < Pixels; ++Pixel)
			{
				Sum += FVector(FLinearColor(FColor(Scan.Colour[Pixel * 4 + 2], Scan.Colour[Pixel * 4 + 1], Scan.Colour[Pixel * 4])));
				Scan.Normal[Pixel * 4 + 1] = 255 - Scan.Normal[Pixel * 4 + 1];
			}
			Sum /= double(Pixels);
			Scan.MeanColour = FLinearColor(float(Sum.X), float(Sum.Y), float(Sum.Z));
		}
		return true;
	}

	template <typename T>
	T* NewAsset(const FString& Name, TArray<UPackage*>& Packages)
	{
		UPackage* Package = CreatePackage(*(EnvGenGeneratedPath() / Name));
		T* Asset = NewObject<T>(Package, *Name, RF_Public | RF_Standalone);
		FAssetRegistryModule::AssetCreated(Asset);
		Package->MarkPackageDirty();
		Packages.Add(Package);
		return Asset;
	}

	UTexture2D* MakeTexture(const FString& Name, int32 Width, int32 Height, ETextureSourceFormat Format, const uint8* Pixels, bool bSrgb, TArray<UPackage*>& Packages,
		TextureCompressionSettings Compression = TC_MAX, bool bVirtual = false, FColor VirtualPadding = FColor::Black)
	{
		UTexture2D* Texture = NewAsset<UTexture2D>(Name, Packages);
		Texture->Source.Init(Width, Height, 1, 1, Format, Pixels);
		Texture->SRGB = bSrgb;
		Texture->CompressionSettings = Compression != TC_MAX ? Compression : (Format == TSF_G8 ? TC_Grayscale : TC_Default);
		Texture->LODGroup = TEXTUREGROUP_World;
		Texture->VirtualTextureStreaming = bVirtual;
		if (bVirtual)
		{
			Texture->PowerOfTwoMode = ETexturePowerOfTwoSetting::PadToPowerOfTwo;
			Texture->PaddingColor = VirtualPadding;
			Texture->bPadWithBorderColor = false;
			Texture->AddressX = TA_Clamp;
			Texture->AddressY = TA_Clamp;
		}
		Texture->PostEditChange();
		if (bVirtual)
		{
			UE_LOG(LogEnvGen, Display, TEXT("%s: virtual=%d, source=%dx%d, padding=%d"), *Name, Texture->VirtualTextureStreaming, Width, Height, int32(Texture->PowerOfTwoMode));
		}
		return Texture;
	}

	/**
	 * Writes which cells lie in a wood into the growth map's alpha. The other channels mark it only by their values
	 * together, and a lawn blending into a bare spot passes through the same values: told apart cell by cell, before
	 * anything is blended, the two cannot be confused.
	 */
	void MarkWoods(TArray64<uint8>& Bgra, int32 Width, int32 Height)
	{
		constexpr int32 Block = 8;
		const int32 Across = FMath::DivideAndRoundUp(Width, Block), Down = FMath::DivideAndRoundUp(Height, Block);
		TArray<int32> Shaded;
		Shaded.SetNumZeroed(Across * Down);
		// Sward in a wood's shade is kept at a height below any open turf's.
		const auto IsShade = [&](int64 At) { return Bgra[At] >= 60 && Bgra[At] <= 104 && Bgra[At + 2] > 200; };
		for (int64 Cell = 0; Cell < int64(Width) * Height; ++Cell)
		{
			Shaded[int32(Cell / Width) / Block * Across + int32(Cell % Width) / Block] += IsShade(Cell * 4);
		}
		for (int32 Y = 0; Y < Height; ++Y)
		{
			for (int32 X = 0; X < Width; ++X)
			{
				const int64 At = (int64(Y) * Width + X) * 4;
				bool bWood = IsShade(At);
				if (!bWood && Bgra[At] < 5 && Bgra[At + 1] < 5)
				{
					// Bare of grass and not trodden: leaf litter if there is shaded sward about, otherwise paving.
					int32 About = 0;
					for (int32 Dy = -1; Dy <= 1; ++Dy)
					{
						for (int32 Dx = -1; Dx <= 1; ++Dx)
						{
							const int32 Bx = X / Block + Dx, By = Y / Block + Dy;
							About += Bx >= 0 && By >= 0 && Bx < Across && By < Down ? Shaded[By * Across + Bx] : 0;
						}
					}
					bWood = About > Block;
				}
				Bgra[At + 3] = bWood ? 255 : 0;
			}
		}
	}

	UTexture2D* MakeRootBoundary(UTexture2D* Masks, UTexture2D* Colour, TArray<UPackage*>& Packages)
	{
		const int32 Width = int32(Masks->Source.GetSizeX()), Height = int32(Masks->Source.GetSizeY());
		const int32 ColourWidth = int32(Colour->Source.GetSizeX()), ColourHeight = int32(Colour->Source.GetSizeY());
		const int32 SampleWidth = FMath::Max(Width, ColourWidth), SampleHeight = FMath::Max(Height, ColourHeight);
		const int32 OutWidth = FMath::Min(SampleWidth, 4096), OutHeight = FMath::Min(SampleHeight, 4096);
		const uint8* MaskBytes = Masks->Source.LockMipReadOnly(0, 0, 0);
		const uint8* ColourBytes = Colour->Source.LockMipReadOnly(0, 0, 0);
		TArray<FColor> Pixels;
		Pixels.SetNumUninitialized(OutWidth * OutHeight);
		for (int32 Y = 0; Y < OutHeight; ++Y)
		{
			for (int32 X = 0; X < OutWidth; ++X)
			{
				FVector4f Sum(0, 0, 0, 0);
				int32 Count = 0;
				const int32 X0 = X * SampleWidth / OutWidth, X1 = (X + 1) * SampleWidth / OutWidth;
				const int32 Y0 = Y * SampleHeight / OutHeight, Y1 = (Y + 1) * SampleHeight / OutHeight;
				for (int32 Sy = Y0; Sy < Y1; ++Sy)
				{
					for (int32 Sx = X0; Sx < X1; ++Sx)
					{
						const int64 Index = (int64(Sy * Height / SampleHeight) * Width + Sx * Width / SampleWidth) * 4;
						const int64 ColourIndex = (int64(Sy * ColourHeight / SampleHeight) * ColourWidth + Sx * ColourWidth / SampleWidth) * 4;
						const float Coverage = FMath::Min((MaskBytes[Index] + MaskBytes[Index + 1] + MaskBytes[Index + 2]) / 255.f, 1.f);
						const float Influence = FMath::Min(Coverage, ColourBytes[ColourIndex + 3] / 255.f);
						const float Scale = Influence / (Coverage + 0.0001f) / 255.f;
						Sum += FVector4f(MaskBytes[Index + 2] * Scale, MaskBytes[Index + 1] * Scale, MaskBytes[Index] * Scale, 1 - Influence);
						++Count;
					}
				}
				Sum /= float(Count);
				Pixels[Y * OutWidth + X] = FColor(uint8(FMath::RoundToInt(Sum.X * 255)), uint8(FMath::RoundToInt(Sum.Y * 255)), uint8(FMath::RoundToInt(Sum.Z * 255)), uint8(FMath::RoundToInt(Sum.W * 255)));
			}
		}
		Colour->Source.UnlockMip(0, 0, 0);
		Masks->Source.UnlockMip(0, 0, 0);
		UTexture2D* Result = MakeTexture(TEXT("T_TurfRootBoundary"), OutWidth, OutHeight, TSF_BGRA8, reinterpret_cast<const uint8*>(Pixels.GetData()), false, Packages, TC_VectorDisplacementmap);
		Result->NeverStream = true;
		Result->MipGenSettings = TMGS_NoMipmaps;
		Result->AddressX = TA_Clamp;
		Result->AddressY = TA_Clamp;
		Result->PostEditChange();
		return Result;
	}

	/** Tileable grey noise: a few octaves of value noise on a lattice that wraps at the texture edge. */
	TArray<uint8> DetailNoise(int32 FirstPeriod = 4)
	{
		const auto Lattice = [](int32 X, int32 Y, int32 Period, int32 Octave)
		{
			const uint32 Hash = HashCombine(HashCombine(GetTypeHash(((X % Period) + Period) % Period), GetTypeHash(((Y % Period) + Period) % Period)), GetTypeHash(Octave));
			return (Hash & 0xffff) / 65535.f;
		};
		TArray<uint8> Pixels;
		Pixels.SetNumUninitialized(DetailPixels * DetailPixels);
		for (int32 Y = 0; Y < DetailPixels; ++Y)
		{
			for (int32 X = 0; X < DetailPixels; ++X)
			{
				float Value = 0, Weight = 0;
				for (int32 Octave = 0; Octave < 5; ++Octave)
				{
					const int32 Period = FirstPeriod << Octave;
					const float Fx = float(X) * Period / DetailPixels, Fy = float(Y) * Period / DetailPixels;
					const int32 X0 = FMath::FloorToInt32(Fx), Y0 = FMath::FloorToInt32(Fy);
					const float Tx = FMath::SmoothStep(0.f, 1.f, Fx - X0), Ty = FMath::SmoothStep(0.f, 1.f, Fy - Y0);
					const float Sample = FMath::Lerp(
						FMath::Lerp(Lattice(X0, Y0, Period, Octave), Lattice(X0 + 1, Y0, Period, Octave), Tx),
						FMath::Lerp(Lattice(X0, Y0 + 1, Period, Octave), Lattice(X0 + 1, Y0 + 1, Period, Octave), Tx), Ty);
					const float Amplitude = 1.f / (1 + Octave);
					Value += Sample * Amplitude;
					Weight += Amplitude;
				}
				Pixels[Y * DetailPixels + X] = uint8(FMath::Clamp(Value / Weight, 0.f, 1.f) * 255);
			}
		}
		return Pixels;
	}

	template <typename T>
	T* Node(UMaterial* Material, int32 X, int32 Y)
	{
		return Cast<T>(UMaterialEditingLibrary::CreateMaterialExpression(Material, T::StaticClass(), X, Y));
	}

	UMaterialExpression* PaddedUv(UMaterial* Material, UMaterialExpression* Uv, UTexture2D* Texture, int32 Y)
	{
		if (Texture->PowerOfTwoMode != ETexturePowerOfTwoSetting::PadToPowerOfTwo)
		{
			return Uv;
		}
		UMaterialExpressionCustom* Scaled = Node<UMaterialExpressionCustom>(Material, -850, Y);
		Scaled->OutputType = CMOT_Float2;
		Scaled->Inputs.Empty();
		FCustomInput& Input = Scaled->Inputs.AddDefaulted_GetRef();
		Input.InputName = TEXT("UV");
		Input.Input.Connect(0, Uv);
		const uint32 Width = uint32(Texture->Source.GetSizeX()), Height = uint32(Texture->Source.GetSizeY());
		Scaled->Code = FString::Printf(TEXT("return UV * float2(%.9f,%.9f);"),
			double(Width) / FMath::RoundUpToPowerOfTwo(Width), double(Height) / FMath::RoundUpToPowerOfTwo(Height));
		return Scaled;
	}

	UMaterialExpressionTextureSample* Sample(UMaterial* Material, UTexture2D* Texture, float QuadsPerRepeat, EMaterialSamplerType Sampler, int32 Y, float TurnDegrees = 0)
	{
		// LandscapeLayerCoords divides the vertex index by MappingScale, so one repeat spans MappingScale quads.
		UMaterialExpressionLandscapeLayerCoords* Coords = Node<UMaterialExpressionLandscapeLayerCoords>(Material, -1100, Y);
		Coords->MappingScale = QuadsPerRepeat;
		Coords->MappingRotation = TurnDegrees;
		UMaterialExpressionTextureSample* Out = Node<UMaterialExpressionTextureSample>(Material, -800, Y);
		Out->Texture = Texture;
		Out->SamplerType = Sampler;
		// One sampler for every texture: a material may bind only 16, and this one has several per class.
		Out->SamplerSource = SSM_Wrap_WorldGroupSettings;
		Out->Coordinates.Connect(0, Coords);
		return Out;
	}

	UMaterialExpression* BombColour(UMaterial* Material, UTexture2D* Texture, float Repeat, UMaterialExpression* Position, UMaterialExpression* Eye, int32 Y)
	{
		UMaterialExpressionLandscapeLayerCoords* Uv = Node<UMaterialExpressionLandscapeLayerCoords>(Material, -1400, Y);
		Uv->MappingScale = Repeat;
		UMaterialExpressionTextureObject* Scan = Node<UMaterialExpressionTextureObject>(Material, -1400, Y + 100);
		Scan->Texture = Texture;
		UMaterialExpressionCustom* Bomb = Node<UMaterialExpressionCustom>(Material, -1000, Y);
		Bomb->OutputType = CMOT_Float3;
		Bomb->Inputs.Empty();
		FCustomInput& Coordinates = Bomb->Inputs.AddDefaulted_GetRef();
		Coordinates.InputName = TEXT("UV");
		Coordinates.Input.Connect(0, Uv);
		FCustomInput& Image = Bomb->Inputs.AddDefaulted_GetRef();
		Image.InputName = TEXT("Scan");
		Image.Input.Connect(0, Scan);
		FCustomInput& Here = Bomb->Inputs.AddDefaulted_GetRef();
		Here.InputName = TEXT("Here");
		Here.Input.Connect(0, Position);
		FCustomInput& Camera = Bomb->Inputs.AddDefaulted_GetRef();
		Camera.InputName = TEXT("Eye");
		Camera.Input.Connect(0, Eye);
		// Close colour stays registered with the scan normal and relief. Offset cells hide distant repeats.
		// A scan's own broad light and dark patches would come round again every repeat and read as ripples, so
		// they are divided out: its last mip is its mean, four before that its patches. Counted from the end,
		// because only the small mips are sure to be loaded. Brightness only: block compression tints mips that small,
		// so the scan's hue is instead drawn most of the way to its mean, which takes its own coloured patches with it.
		Bomb->Code = TEXT(R"(
float2 dx=ddx(UV), dy=ddy(UV);
uint wide,high,levels; Scan.GetDimensions(0,wide,high,levels);
float last=float(levels)-1;
float3 mean=Texture2DSampleLevel(Scan,ScanSampler,UV,last).rgb;
#define LUM(c) max(dot(c,float3(0.2126,0.7152,0.0722)),0.002)
struct Evener {
 float3 at(float3 c, float3 patches, float3 mean) {
  c*=LUM(mean)/LUM(patches);
  return lerp(c,mean*LUM(c)/LUM(mean),0.6);
 }
};
Evener evener;
#define EVEN(p) evener.at(Texture2DSampleGrad(Scan,ScanSampler,p,dx,dy).rgb,Texture2DSampleLevel(Scan,ScanSampler,p,max(last-4,0)).rgb,mean)
float blend=smoothstep(1500,3000,distance(Here,Eye));
[branch] if(blend<=0) return EVEN(UV);
float2 skew = float2(UV.x + UV.y*0.57735027, UV.y*1.15470054);
float2 cell = floor(skew), f = frac(skew);
float2 a, b, c; float3 w;
if(f.x+f.y < 1) { a=cell; b=cell+float2(1,0); c=cell+float2(0,1); w=float3(1-f.x-f.y,f.x,f.y); }
else { a=cell+1; b=cell+float2(0,1); c=cell+float2(1,0); w=float3(f.x+f.y-1,1-f.x,1-f.y); }
float2 ha=frac(sin(float2(dot(a,float2(127.1,311.7)),dot(a,float2(269.5,183.3))))*43758.5453);
float2 hb=frac(sin(float2(dot(b,float2(127.1,311.7)),dot(b,float2(269.5,183.3))))*43758.5453);
float2 hc=frac(sin(float2(dot(c,float2(127.1,311.7)),dot(c,float2(269.5,183.3))))*43758.5453);
w *= w; w *= w; w /= max(dot(w,1),0.00001);
float3 varied=EVEN(UV+ha)*w.x
     + EVEN(UV+hb)*w.y
     + EVEN(UV+hc)*w.z;
[branch] if(blend>=1) return varied;
return lerp(EVEN(UV),varied,blend);
#undef EVEN
#undef LUM
)");
		return Bomb;
	}

	/** The compile errors of a material, logged; the level build fails on any, because a material that does not compile draws nothing. */
	int32 CompileErrors(UMaterial* Material)
	{
		int32 Count = 0;
		if (const FMaterialResource* Resource = Material->GetMaterialResource(GMaxRHIShaderPlatform))
		{
			for (const FString& Error : Resource->GetCompileErrors())
			{
				UE_LOG(LogEnvGen, Error, TEXT("%s does not compile: %s"), *Material->GetName(), *Error);
				++Count;
			}
		}
		return Count;
	}


	struct FLawnTextures
	{
		TArray<UTexture2D*> Surfaces;
		TArray<FLinearColor> Means, BaseColours;
		UTexture2D* DeadMasks = nullptr;
		UTexture2D* ColourControls = nullptr;
		float RepeatCm = 100;
		UTexture2D* Normal = nullptr;
	};

	FLawnTextures MakeLawnTextures(const FTurf& Turf, UTexture2D* ColourControls, TArray<UPackage*>& Packages)
	{
		FLawnTextures Result;
		Result.ColourControls = ColourControls;
		if (Turf.FieldGreen.IsEmpty()) return Result;
		Result.RepeatCm = Turf.LawnRepeatCm;
		const int32 Pixels = FMath::RoundToInt(Turf.LawnRepeatCm / 100 * Turf.LawnPixelsPerM);
		TArray<FColor> Leaves;
		Leaves.Init(FColor(90, 128, 255), Pixels * Pixels);
		FRandomStream Random(71);
		const int32 LeafCount = FMath::RoundToInt(FMath::Square(Turf.LawnRepeatCm / 100) * Turf.LawnLeavesPerM2);
		for (int32 Blade = 0; Blade < LeafCount; ++Blade)
		{
			const FVector2f Root(Random.FRand() * Pixels, Random.FRand() * Pixels);
			const float Angle = Random.FRand() * 2 * PI;
			const FVector2f Along(FMath::Cos(Angle), FMath::Sin(Angle)), Across(-Along.Y, Along.X);
			const float Length = Random.FRandRange(15, 40), Width = Random.FRandRange(0.7f, 1.5f);
			const float Curve = Random.FRandRange(-7, 7);
			const uint8 Palette = uint8(Random.RandRange(0, 255)), Soil = uint8(Random.RandRange(0, 255));
			for (int32 Step = 0; Step <= FMath::CeilToInt(Length); ++Step)
			{
				const float T = FMath::Min(Step / Length, 1.f);
				const FVector2f Centre = Root + Along * (Length * T) + Across * (Curve * T * T);
				const int32 Radius = FMath::CeilToInt(Width * (1 - T));
				for (int32 Dy = -Radius; Dy <= Radius; ++Dy)
				{
					for (int32 Dx = -Radius; Dx <= Radius; ++Dx)
					{
						if (Dx * Dx + Dy * Dy > FMath::Square(Width * (1 - T) + 0.5f)) continue;
						const int32 X = (FMath::FloorToInt(Centre.X) + Dx + Pixels) % Pixels;
						const int32 Y = (FMath::FloorToInt(Centre.Y) + Dy + Pixels) % Pixels;
						Leaves[Y * Pixels + X] = FColor(uint8(100 + 135 * FMath::Sin(T * PI)), Palette, Soil);
					}
				}
			}
		}
		TArray<float> PaletteValues;
		PaletteValues.Init(0, Leaves.Num());
		TArray<uint8> SpatialValues;
		SpatialValues.SetNumUninitialized(Leaves.Num());
		int64 SpatialHistogram[256] = {};
		const double TuftDiameter = FMath::Sqrt(double(Turf.DryTuftMinCm) * Turf.DryTuftMaxCm);
		const int32 FirstPeriod = TuftDiameter > 0
			? FMath::RoundToInt(FMath::Clamp(double(Turf.LawnRepeatCm) / TuftDiameter, 1.0, double(DetailPixels / 16))) : 4;
		const TArray<uint8> PaletteNoise = DetailNoise(FirstPeriod);
		for (int32 Y = 0; Y < Pixels; ++Y)
		{
			for (int32 X = 0; X < Pixels; ++X)
			{
				const float Fx = (X + 0.5f) * DetailPixels / Pixels - 0.5f, Fy = (Y + 0.5f) * DetailPixels / Pixels - 0.5f;
				const int32 X0 = FMath::FloorToInt(Fx), Y0 = FMath::FloorToInt(Fy);
				const auto At = [&](int32 Sx, int32 Sy)
				{
					return PaletteNoise[((Sy + DetailPixels) % DetailPixels) * DetailPixels + (Sx + DetailPixels) % DetailPixels] / 255.f;
				};
				PaletteValues[Y * Pixels + X] = FMath::Lerp(FMath::Lerp(At(X0, Y0), At(X0 + 1, Y0), Fx - X0),
					FMath::Lerp(At(X0, Y0 + 1), At(X0 + 1, Y0 + 1), Fx - X0), Fy - Y0);
				const uint8 Spatial = uint8(FMath::RoundToInt(PaletteValues[Y * Pixels + X] * 255));
				SpatialValues[Y * Pixels + X] = Spatial;
				++SpatialHistogram[Spatial];
			}
		}
		uint8 SpatialQuartiles[3] = {};
		int64 Cumulative = 0;
		int32 Quantile = 0;
		for (int32 Bin = 0; Bin < 256; ++Bin)
		{
			Cumulative += SpatialHistogram[Bin];
			while (Quantile < 3 && Cumulative * 4 >= int64(Leaves.Num()) * (Quantile + 1)) SpatialQuartiles[Quantile++] = uint8(Bin);
		}
		TArray<uint32> PaletteTies;
		TArray<int32> PaletteOrder;
		PaletteTies.Reserve(Leaves.Num());
		PaletteOrder.Reserve(Leaves.Num());
		const float LeafWeight = Turf.LawnPaletteLeafShare.IsSet() ? Turf.LawnPaletteLeafShare.GetValue() / 1.1f : 0.5f;
		const float SpatialWeight = Turf.LawnPaletteLeafShare.IsSet() ? 1 - Turf.LawnPaletteLeafShare.GetValue() : 1.f;
		for (int32 Index = 0; Index < Leaves.Num(); ++Index)
		{
			uint32 Tie = uint32(Index) + 71u;
			Tie = (Tie ^ (Tie >> 16)) * 0x7feb352du;
			Tie = (Tie ^ (Tie >> 15)) * 0x846ca68bu;
			Tie ^= Tie >> 16;
			PaletteValues[Index] *= SpatialWeight;
			PaletteValues[Index] += Leaves[Index].G * (LeafWeight / 255) + Leaves[Index].B * (0.1f * LeafWeight / 255);
			PaletteTies.Add(Tie);
			PaletteOrder.Add(Index);
		}
		PaletteOrder.Sort([&](int32 A, int32 B)
		{
			return PaletteValues[A] == PaletteValues[B] ? PaletteTies[A] < PaletteTies[B] : PaletteValues[A] < PaletteValues[B];
		});
		TArray<float> PaletteRank;
		PaletteRank.SetNumUninitialized(Leaves.Num());
		for (int32 Rank = 0; Rank < PaletteOrder.Num(); ++Rank) PaletteRank[PaletteOrder[Rank]] = (Rank + 0.5f) / PaletteOrder.Num();
		TArray<FColor> Normals;
		Normals.SetNumUninitialized(Pixels * Pixels);
		for (int32 Y = 0; Y < Pixels; ++Y)
		{
			for (int32 X = 0; X < Pixels; ++X)
			{
				const float Dx = (float(Leaves[Y * Pixels + (X + 1) % Pixels].R) - Leaves[Y * Pixels + (X + Pixels - 1) % Pixels].R) / 255.f;
				const float Dy = (float(Leaves[((Y + 1) % Pixels) * Pixels + X].R) - Leaves[((Y + Pixels - 1) % Pixels) * Pixels + X].R) / 255.f;
				const FVector3f N = FVector3f(-Dx * 0.6f, -Dy * 0.6f, 1).GetSafeNormal();
				Normals[Y * Pixels + X] = FColor(uint8((N.X * 0.5f + 0.5f) * 255), uint8((N.Y * 0.5f + 0.5f) * 255), uint8((N.Z * 0.5f + 0.5f) * 255));
			}
		}
		for (int32 Surface = 0; Surface < Turf.FieldGreen.Num(); ++Surface)
		{
			TArray<FColor> Colours;
			Colours.Reserve(Leaves.Num());
			const FVector3f Mix = Turf.FieldMix[Surface];
			const FLinearColor BaseColour = Turf.bSoilCandidateIsBareSoil ? Turf.FieldSoil : Turf.FieldDry[Surface] * Turf.RootShade;
			Result.BaseColours.Add(BaseColour);
			FVector Mean(0);
			int64 SpatialTotals[4] = {}, SpatialGreen[4] = {};
			for (int32 Index = 0; Index < Leaves.Num(); ++Index)
			{
				const FColor& Leaf = Leaves[Index];
				const float Rank = PaletteRank[Index];
				const uint8 Spatial = SpatialValues[Index];
				const int32 Bucket = int32(Spatial > SpatialQuartiles[0]) + int32(Spatial > SpatialQuartiles[1]) + int32(Spatial > SpatialQuartiles[2]);
				++SpatialTotals[Bucket];
				if (Rank < Mix.X) ++SpatialGreen[Bucket];
				const FLinearColor Colour = Rank < Mix.X ? Turf.FieldGreen[Surface]
					: Rank < Mix.X + Mix.Y ? Turf.FieldDry[Surface] : BaseColour;
				const float Shade = 0.7f + Leaf.R / 255.f * 0.5f;
				FColor Packed = (Colour * Shade).ToFColorSRGB();
				// Alpha carries the shaded base contribution so upright blades retain dry vegetation colour.
				Packed.A = Rank >= Mix.X + Mix.Y ? uint8(Shade / 1.2f * 255) : 0;
				const FLinearColor Linear(Packed);
				Mean += FVector(Linear.R, Linear.G, Linear.B);
				Colours.Add(Packed);
			}
			Mean /= double(Leaves.Num());
			UE_LOG(LogEnvGen, Display, TEXT("Lawn %d texture-pixel green fractions by spatial quartile: %.4f %.4f %.4f %.4f"), Surface,
				double(SpatialGreen[0]) / FMath::Max<int64>(SpatialTotals[0], 1), double(SpatialGreen[1]) / FMath::Max<int64>(SpatialTotals[1], 1),
				double(SpatialGreen[2]) / FMath::Max<int64>(SpatialTotals[2], 1), double(SpatialGreen[3]) / FMath::Max<int64>(SpatialTotals[3], 1));
			Result.Means.Add(FLinearColor(float(Mean.X), float(Mean.Y), float(Mean.Z)));
			Result.Surfaces.Add(MakeTexture(FString::Printf(TEXT("T_Lawn_%d"), Surface), Pixels, Pixels, TSF_BGRA8,
				reinterpret_cast<const uint8*>(Colours.GetData()), true, Packages));
		}
		TArray<FColor> DeadMasks;
		DeadMasks.Reserve(PaletteRank.Num());
		for (float Rank : PaletteRank)
		{
			DeadMasks.Add(FColor(Rank >= Turf.FieldMix[0].X ? 255 : 0, Rank >= Turf.FieldMix[1].X ? 255 : 0, Rank >= Turf.FieldMix[2].X ? 255 : 0, 255));
		}
		Result.DeadMasks = MakeTexture(TEXT("T_LawnDeadMasks"), Pixels, Pixels, TSF_BGRA8, reinterpret_cast<const uint8*>(DeadMasks.GetData()), false, Packages, TC_VectorDisplacementmap);
		Result.DeadMasks->NeverStream = true;
		Result.DeadMasks->MipGenSettings = TMGS_NoMipmaps;
		Result.DeadMasks->PostEditChange();
		Result.Normal = MakeTexture(TEXT("T_LawnNormal"), Pixels, Pixels, TSF_BGRA8, reinterpret_cast<const uint8*>(Normals.GetData()), false, Packages, TC_Normalmap);
		return Result;
	}

	/** How bright the top of a sward is beside a single leaf lit alone: part of what shows between tips is shadow. A prior. */
	constexpr float SwardTopShade = 0.86f;

	/** One of the live weather scalars, as a material reads it. */
	UMaterialExpression* LiveCondition(UMaterial* Material, const TCHAR* Name, int32 X, int32 Y)
	{
		UMaterialExpressionCollectionParameter* Parameter = Node<UMaterialExpressionCollectionParameter>(Material, X, Y);
		Parameter->Collection = EnvGenConditionsCollection();
		Parameter->ParameterName = Name;
		Parameter->ParameterId = Parameter->Collection->GetParameterId(Name);
		return Parameter;
	}

	/**
	 * Specular that dies away with distance. Seen low and far off, a field or a lot is all small shadowed gaps and has
	 * no sheen; one flat surface standing in for it would go white towards the horizon. Water still shines.
	 */
	UMaterialExpression* MattWithDistance(UMaterial* Material, UMaterialExpression* Here, UMaterialExpression* Eye, float Near, float Far, float FromCm, float ToCm, int32 X, int32 Y, float WetShine = 0.3f)
	{
		UMaterialExpressionCustom* Specular = Node<UMaterialExpressionCustom>(Material, X, Y);
		Specular->OutputType = CMOT_Float1;
		Specular->Inputs.Empty();
		for (const auto& Pair : {TPair<const TCHAR*, UMaterialExpression*>(TEXT("Here"), Here), TPair<const TCHAR*, UMaterialExpression*>(TEXT("Eye"), Eye),
			TPair<const TCHAR*, UMaterialExpression*>(TEXT("Wet"), LiveCondition(Material, TEXT("Wetness"), X - 200, Y + 50))})
		{
			FCustomInput& Input = Specular->Inputs.AddDefaulted_GetRef();
			Input.InputName = Pair.Key;
			Input.Input.Connect(0, Pair.Value);
		}
		Specular->Code = FString::Printf(TEXT("return max(lerp(%.4f,%.4f,smoothstep(%.1f,%.1f,distance(Here,Eye))),%.2f*Wet);"), Near, Far, FromCm, ToCm, WetShine);
		return Specular;
	}

	/**
	 * HLSL for unevenness at three sizes, each gone before it is finer than a pixel: `float uneven` about zero from
	 * `float2 metres`. The footprint is taken across and along the view together, so a low view keeps the streaks a
	 * real field has and does not shimmer.
	 */
	FString UnevenCode(const TCHAR* Sizes, const TCHAR* Strengths)
	{
		return FString::Printf(TEXT(R"(#define UH(q) frac(sin(dot(q,float2(127.1,311.7)))*43758.5453)
float uneven=0;
{
 float foot=sqrt(max(length(ddx(metres))*length(ddy(metres)),1e-8));
 float3 sizes=%s, strengths=%s;
 [unroll] for(int o=0;o<3;o++)
 {
  float2 q=float2(metres.x*0.8-metres.y*0.6,metres.x*0.6+metres.y*0.8)/sizes[o]+o*17.3;
  float2 i=floor(q), f=frac(q); f=f*f*(3-2*f);
  float v=lerp(lerp(UH(i),UH(i+float2(1,0)),f.x),lerp(UH(i+float2(0,1)),UH(i+float2(1,1)),f.x),f.y)-0.5;
  uneven+=v*strengths[o]*(1-smoothstep(0.25,0.7,foot/sizes[o]));
 }
}
#undef UH
)"), Sizes, Strengths);
	}

	UMaterialExpression* LawnFarBlend(UMaterial* Material, UMaterialExpression* Here, UMaterialExpression* Eye, UMaterialExpression* SurfaceUp, const FTurf& Turf)
	{
		UMaterialExpressionCustom* Blend = Node<UMaterialExpressionCustom>(Material, -1000, -900);
		Blend->OutputType = CMOT_Float1;
		Blend->Inputs.Empty();
		for (const auto& Pair : {TPair<const TCHAR*, UMaterialExpression*>(TEXT("Here"), Here), TPair<const TCHAR*, UMaterialExpression*>(TEXT("Eye"), Eye)})
		{
			FCustomInput& Input = Blend->Inputs.AddDefaulted_GetRef();
			Input.InputName = Pair.Key;
			Input.Input.Connect(0, Pair.Value);
		}
		if (Turf.CalibrationFadeEndCm <= Turf.CalibrationFadeStartCm)
		{
			Blend->Code = TEXT("return 1;");
			return Blend;
		}
		const FString Original = FString::Printf(TEXT("smoothstep(%.3f,%.3f,d)"), Turf.CalibrationFadeStartCm, Turf.CalibrationFadeEndCm);
		float HoldEndCm = 0;
		for (const FTuftVariety& Variety : Turf.Varieties)
		{
			if (Variety.Name == FName(TEXT("clump"))) HoldEndCm = float(Variety.EndCullCm);
		}
		Blend->Code = TEXT("float d=distance(Here,Eye); return ") + Original + TEXT(";");
		if (SurfaceUp && HoldEndCm > Turf.CalibrationFadeEndCm && Turf.GrazingViewSineEnd > Turf.GrazingViewSineStart)
		{
			FCustomInput& Up = Blend->Inputs.AddDefaulted_GetRef();
			Up.InputName = TEXT("Up");
			Up.Input.Connect(0, SurfaceUp);
			Blend->Code = TEXT("float d=distance(Here,Eye); ") + FString::Printf(TEXT("float grazing=1-smoothstep(%.6f,%.6f,saturate(dot(normalize(Up),(Eye-Here)/max(d,1)))); return lerp("), Turf.GrazingViewSineStart, Turf.GrazingViewSineEnd)
				+ Original + FString::Printf(TEXT(",smoothstep(%.3f,%.3f,d),grazing);"), Turf.CalibrationFadeEndCm, HoldEndCm);
		}
		return Blend;
	}

	UMaterialExpression* LawnSurface(UMaterial* Material, UMaterialExpression* FarAlbedo, UMaterialExpression* SiteAlbedo,
		const FLawnTextures& Lawn, UMaterialExpression* Coords, UMaterialExpression* FarBlend, const FManifest& Manifest, bool bVegetation = false, bool bBladeRoot = false)
	{
		if (!Lawn.ColourControls || Manifest.Turf.FieldGreen.IsEmpty()) return FarAlbedo;
		UMaterialExpressionTextureSample* Controls = Node<UMaterialExpressionTextureSample>(Material, -600, -650);
		Controls->Texture = Lawn.ColourControls;
		Controls->SamplerType = SAMPLERTYPE_LinearColor;
		Controls->SamplerSource = SSM_Wrap_WorldGroupSettings;
		Controls->Coordinates.Connect(0, Coords);
		UMaterialExpressionMultiply* LawnUv = Node<UMaterialExpressionMultiply>(Material, -600, -550);
		LawnUv->A.Connect(0, Coords);
		LawnUv->ConstB = float(Manifest.TileSizeCm / Lawn.RepeatCm);
		UMaterialExpressionCustom* Surface = Node<UMaterialExpressionCustom>(Material, -100, -600);
		Surface->OutputType = CMOT_Float3;
		Surface->Inputs.Empty();
		for (const auto& Pair : {TPair<const TCHAR*, UMaterialExpression*>(TEXT("Far"), FarAlbedo),
			TPair<const TCHAR*, UMaterialExpression*>(TEXT("Site"), SiteAlbedo),
			TPair<const TCHAR*, UMaterialExpression*>(TEXT("Condition"), Controls),
			TPair<const TCHAR*, UMaterialExpression*>(TEXT("Tile"), Coords),
			TPair<const TCHAR*, UMaterialExpression*>(TEXT("FarBlend"), FarBlend)})
		{
			FCustomInput& Input = Surface->Inputs.AddDefaulted_GetRef();
			Input.InputName = Pair.Key;
			Input.Input.Connect(0, Pair.Value);
		}
		FString VegetationCode;
		for (int32 Index = 0; Index < Lawn.Surfaces.Num(); ++Index)
		{
			UMaterialExpressionTextureSample* Leaves = Node<UMaterialExpressionTextureSample>(Material, -400, -550 + Index * 100);
			Leaves->Texture = Lawn.Surfaces[Index];
			Leaves->SamplerType = SAMPLERTYPE_Color;
			Leaves->SamplerSource = SSM_Wrap_WorldGroupSettings;
			Leaves->Coordinates.Connect(0, LawnUv);
			if (bBladeRoot)
			{
				// A blade keeps the colour of its root, at the same mip as its living/dead height mask.
				Leaves->MipValueMode = TMVM_MipLevel;
				Leaves->ConstMipValue = 0;
			}
			FCustomInput& Input = Surface->Inputs.AddDefaulted_GetRef();
			Input.InputName = FName(*FString::Printf(TEXT("Lawn%d"), Index));
			Input.Input.Connect(0, Leaves);
			if (bVegetation)
			{
				FCustomInput& Alpha = Surface->Inputs.AddDefaulted_GetRef();
				Alpha.InputName = FName(*FString::Printf(TEXT("Soil%d"), Index));
				Alpha.Input.Connect(4, Leaves);
				const FLinearColor Delta = (Manifest.Turf.FieldDry[Index] - Lawn.BaseColours[Index]) * 1.2f;
				VegetationCode += FString::Printf(TEXT("Lawn%d += Soil%d*float3(%.9f,%.9f,%.9f);"), Index, Index, Delta.R, Delta.G, Delta.B);
			}
		}
		const FTurf& Turf = Manifest.Turf;
		// One maintained reference preserves condition colour differences; site luminance supplies local variation.
		const FLinearColor Reference = Lawn.Means[0];
		const float ReferenceY = Reference.R * 0.2126f + Reference.G * 0.7152f + Reference.B * 0.0722f;
		const float CanopyShade = bVegetation ? 1.f : Turf.RootShade;
		Surface->Code = VegetationCode + FString::Printf(TEXT("float3 lawn=lerp(lerp(Lawn0,Lawn1,Condition.r),Lawn2,Condition.g); float brightness=dot(Site,float3(0.2126,0.7152,0.0722))/max(%.9f,0.0001); lawn*=brightness;"), ReferenceY);
		// Where the blades thin out with distance the ground takes over as the top of the same sward: the same leaves,
		// brighter than the floor between blades, with the light and dark of tufts. No other picture is faded in.
		if (bBladeRoot)
		{
			Surface->Code += FString::Printf(TEXT(" return lawn*lerp(%.6f,1.0,FarBlend);"), CanopyShade);
		}
		else
		{
			Surface->Code += FString::Printf(TEXT(" float2 metres=Tile*%.6f;\n"), Manifest.TileSizeCm / 100)
				+ UnevenCode(TEXT("float3(0.35,1.1,3.7)"), TEXT("float3(0.60,0.40,0.26)"))
				+ FString::Printf(TEXT("float3 top=lawn*(1+uneven)*lerp(float3(1,1,1),float3(1.05,1.0,0.90),saturate(0.5+uneven*1.5)); return lerp(lawn*%.6f,top*%.6f,FarBlend);"), CanopyShade, SwardTopShade);
		}
		return Surface;
	}

	UMaterialExpression* NearSurfaceWeights(UMaterial* Material, UMaterialExpression* Coords, UTexture2D* RootBoundary,
		UTexture2D* FallbackWeights, const FManifest& Manifest)
	{
		// No real edge between turf and paving is a drawn curve: grass creeps over in one place and is trodden back in
		// the next, by a hand's width. Ground and blades both read the boundary here, so they keep to the same line.
		UMaterialExpressionCustom* Worn = Node<UMaterialExpressionCustom>(Material, -1100, 1700);
		Worn->OutputType = CMOT_Float2;
		Worn->Inputs.Empty();
		FCustomInput& WornInput = Worn->Inputs.AddDefaulted_GetRef();
		WornInput.InputName = TEXT("UV");
		WornInput.Input.Connect(0, Coords);
		Worn->Code = FString::Printf(TEXT(R"(#define H(q) frac(sin(dot(q,float2(127.1,311.7)))*43758.5453)
#define VN(p,o) { float2 i=floor(p), f=frac(p); f=f*f*(3-2*f); o=lerp(lerp(H(i),H(i+float2(1,0)),f.x),lerp(H(i+float2(0,1)),H(i+float2(1,1)),f.x),f.y); }
float2 m=UV*%.6f;
float a; VN(m/0.37+3.0,a); float b; VN(m/0.37+57.0,b);
float c; VN(m/1.7+19.0,c); float d; VN(m/1.7+83.0,d);
#undef VN
#undef H
return UV+((float2(a,b)-0.5)*0.11+(float2(c,d)-0.5)*0.17)/%.6f;)"), Manifest.TileSizeCm / 100, Manifest.TileSizeCm / 100);
		Coords = Worn;
		UMaterialExpressionTextureSample* FallbackAt = Node<UMaterialExpressionTextureSample>(Material, -900, 1700);
		FallbackAt->Texture = FallbackWeights;
		FallbackAt->SamplerType = SAMPLERTYPE_LinearColor;
		FallbackAt->Coordinates.Connect(0, Coords);
		FallbackAt->MipValueMode = TMVM_MipLevel;
		FallbackAt->ConstMipValue = 0;
		UMaterialExpression* RootWeight = FallbackAt;
		if (RootBoundary)
		{
			UMaterialExpressionCustom* NativeUv = Node<UMaterialExpressionCustom>(Material, -900, 1600);
			NativeUv->OutputType = CMOT_Float2;
			NativeUv->Inputs.Empty();
			FCustomInput& In = NativeUv->Inputs.AddDefaulted_GetRef();
			In.InputName = TEXT("UV");
			In.Input.Connect(0, Coords);
			NativeUv->Code = FString::Printf(TEXT("return (UV*%.6f-float2(%.6f,%.6f))/float2(%.6f,%.6f);"), Manifest.TileSizeCm / 100, Manifest.OrthoSouthM, Manifest.OrthoWestM, Manifest.OrthoNorthM, Manifest.OrthoEastM);
			UMaterialExpressionTextureSample* NativeAt = Node<UMaterialExpressionTextureSample>(Material, -700, 1600);
			NativeAt->Texture = RootBoundary;
			NativeAt->SamplerType = SAMPLERTYPE_LinearColor;
			NativeAt->Coordinates.Connect(0, NativeUv);
			NativeAt->MipValueMode = TMVM_MipLevel;
			NativeAt->ConstMipValue = 0;
			UMaterialExpressionCustom* Combined = Node<UMaterialExpressionCustom>(Material, -500, 1600);
			Combined->OutputType = CMOT_Float3;
			Combined->Inputs.Empty();
			for (const auto& Pair : {TPair<const TCHAR*, UMaterialExpression*>(TEXT("Fallback"), FallbackAt), TPair<const TCHAR*, UMaterialExpression*>(TEXT("Native"), NativeAt), TPair<const TCHAR*, UMaterialExpression*>(TEXT("UV"), NativeUv)})
			{
				FCustomInput& Input = Combined->Inputs.AddDefaulted_GetRef();
				Input.InputName = Pair.Key;
				Input.Input.Connect(0, Pair.Value);
			}
			FCustomInput& Alpha = Combined->Inputs.AddDefaulted_GetRef();
			Alpha.InputName = TEXT("NativeAlpha");
			Alpha.Input.Connect(4, NativeAt);
			Combined->Code = TEXT("float3 weights=all(UV>=0)&&all(UV<1) ? Native.rgb+Fallback.rgb*NativeAlpha : Fallback.rgb; return weights/max(dot(weights,float3(1,1,1)),0.0001);");
			RootWeight = Combined;
		}
		return RootWeight;
	}

	float BladeArchPeak(float Arch)
	{
		const float T = Arch > 1.f / PI ? FMath::Acos(-1.f / (PI * Arch)) / PI : 1.f;
		return T + Arch * FMath::Sin(PI * T);
	}

	// The strip is a sequence of planar trapezoids. Area is linear in its root half-width.
	double BladeUnitArea(float Height, float Span, float Arch, int32 Segments)
	{
		const float Peak = BladeArchPeak(Arch);
		float PreviousX = 0, PreviousZ = -2, PreviousWidth = 0.2f;
		double Area = 0;
		for (int32 Level = 1; Level <= Segments; ++Level)
		{
			const float T = float(Level) / Segments;
			const float X = Span * T * T, Z = Height * (T + Arch * FMath::Sin(PI * T)) / Peak - 2 * (1 - T);
			const float Width = (1 - T) * FMath::Lerp(0.2f, 1.f, FMath::Min(T * 4.f, 1.f));
			Area += (PreviousWidth + Width) * FMath::Sqrt(FMath::Square(double(X) - PreviousX) + FMath::Square(double(Z) - PreviousZ));
			PreviousX = X;
			PreviousZ = Z;
			PreviousWidth = Width;
		}
		return Area;
	}

	struct FGrassBlade
	{
		FVector2f Root, Along, Across;
		float Height, Width, Lean, Arch, Seed;
		FLinearColor Colour;
		float TipTwistRad = 0, CupDepthHalfWidth = 0;
	};

	struct FNearGeometryMetrics
	{
		double RawAreaCm2 = 0, FinalAreaCm2 = 0;
		float AreaScale = 1, MaxVertexDistance = 0, MaxBladeDistance = 0;
		float MaxPeakCm = 0, MaxRootPlanarCm = 0, MaxWidthCm = 0, MinZCm = 0;
		float MinNormalWindingDot = 1;
	};

	TOptional<FNearGeometryMetrics> AppendCuppedNearTuft(FMeshDescription& Mesh, FPolygonGroupID Group,
		TConstArrayView<FGrassBlade> Blades, double ReferenceAreaCm2)
	{
		constexpr int32 Segments = 5, Columns = 3, Tip = Segments * Columns, VertexCount = Tip + 1;
		struct FLeafGeometry { FVector3f Points[VertexCount]; };
		TArray<FLeafGeometry> Leaves;
		Leaves.SetNum(Blades.Num());
		TArray<FIntVector> Triangles;
		for (int32 Row = 0; Row < Segments - 1; ++Row)
		{
			for (int32 Column = 0; Column < Columns - 1; ++Column)
			{
				const int32 A = Row * Columns + Column, B = A + 1, C = B + Columns, D = A + Columns;
				Triangles.Add(FIntVector(A, B, C));
				Triangles.Add(FIntVector(A, C, D));
			}
		}
		for (int32 Column = 0; Column < Columns - 1; ++Column)
		{
			Triangles.Add(FIntVector((Segments - 1) * Columns + Column, (Segments - 1) * Columns + Column + 1, Tip));
		}
		const auto Cross = [](const FLeafGeometry& Leaf, const FIntVector& Triangle)
		{
			const FVector3d A(Leaf.Points[Triangle.X]);
			return FVector3d::CrossProduct(FVector3d(Leaf.Points[Triangle.Z]) - A, FVector3d(Leaf.Points[Triangle.Y]) - A);
		};
		FNearGeometryMetrics Metrics;
		for (int32 I = 0; I < Blades.Num(); ++I)
		{
			const FGrassBlade& Blade = Blades[I];
			FLeafGeometry& Leaf = Leaves[I];
			const FVector3f Root(Blade.Root.X, Blade.Root.Y, 0), Along(Blade.Along.X, Blade.Along.Y, 0), Across(Blade.Across.X, Blade.Across.Y, 0);
			const float Peak = BladeArchPeak(Blade.Arch);
			for (int32 Row = 0; Row <= Segments; ++Row)
			{
				const float T = float(Row) / Segments;
				const FVector3f Centre = Along * (Blade.Lean * T * T)
					+ FVector3f(0, 0, Blade.Height * (T + Blade.Arch * FMath::Sin(PI * T)) / Peak - 2 * (1 - T));
				if (Row == Segments)
				{
					Leaf.Points[Tip] = Root + Centre;
					break;
				}
				const FVector3f Tangent = (Along * (2 * Blade.Lean * T)
					+ FVector3f(0, 0, Blade.Height * (1 + Blade.Arch * PI * FMath::Cos(PI * T)) / Peak + 2)).GetSafeNormal();
				const FVector3f Normal = FVector3f::CrossProduct(Tangent, Across);
				const float Angle = Blade.TipTwistRad * (3 * T * T - 2 * T * T * T);
				const FVector3f TwistedAcross = Across * FMath::Cos(Angle) + Normal * FMath::Sin(Angle);
				const FVector3f TwistedNormal = -Across * FMath::Sin(Angle) + Normal * FMath::Cos(Angle);
				const float Width = Blade.Width * (1 - T) * FMath::Lerp(0.2f, 1.f, FMath::Min(4 * T, 1.f));
				const float Cup = Blade.CupDepthHalfWidth * FMath::Sin(PI * T);
				for (int32 Column = 0; Column < Columns; ++Column)
				{
					const float U = 2.f * Column / (Columns - 1) - 1;
					Leaf.Points[Row * Columns + Column] = Root + Centre + Width * (U * TwistedAcross + Cup * U * U * TwistedNormal);
				}
			}
			for (const FIntVector& Triangle : Triangles)
			{
				const double Area = Cross(Leaf, Triangle).Size() * 0.5;
				if (!FMath::IsFinite(Area) || Area <= 0) return {};
				Metrics.RawAreaCm2 += Area;
			}
		}
		// Scaling about each unchanged root holds total triangle area without flattening individual leaf variation.
		Metrics.AreaScale = float(FMath::Sqrt(ReferenceAreaCm2 / Metrics.RawAreaCm2));
		if (!FMath::IsFinite(Metrics.AreaScale) || Metrics.AreaScale <= 0) return {};
		FStaticMeshAttributes Attributes(Mesh);
		auto Positions = Attributes.GetVertexPositions();
		auto Normals = Attributes.GetVertexInstanceNormals();
		auto Uvs = Attributes.GetVertexInstanceUVs();
		auto Colours = Attributes.GetVertexInstanceColors();
		for (int32 I = 0; I < Blades.Num(); ++I)
		{
			const FGrassBlade& Blade = Blades[I];
			FLeafGeometry& Leaf = Leaves[I];
			const FVector3f Root(Blade.Root.X, Blade.Root.Y, 0);
			FVector3f VertexNormals[VertexCount] = {};
			FVertexInstanceID Instances[VertexCount];
			for (FVector3f& Point : Leaf.Points)
			{
				Point = Root + Metrics.AreaScale * (Point - Root);
				if (Point.ContainsNaN()) return {};
				Metrics.MaxVertexDistance = FMath::Max(Metrics.MaxVertexDistance, Point.Size());
				Metrics.MaxBladeDistance = FMath::Max(Metrics.MaxBladeDistance, (Point - Root).Size());
				Metrics.MaxRootPlanarCm = FMath::Max(Metrics.MaxRootPlanarCm, FVector2f(Point.X - Root.X, Point.Y - Root.Y).Size());
				Metrics.MaxPeakCm = FMath::Max(Metrics.MaxPeakCm, Point.Z);
				Metrics.MinZCm = FMath::Min(Metrics.MinZCm, Point.Z);
			}
			for (int32 Row = 0; Row < Segments; ++Row)
			{
				Metrics.MaxWidthCm = FMath::Max(Metrics.MaxWidthCm, (Leaf.Points[Row * Columns + Columns - 1] - Leaf.Points[Row * Columns]).Size());
			}
			for (const FIntVector& Triangle : Triangles)
			{
				const FVector3d FaceNormal = Cross(Leaf, Triangle);
				const double Area = FaceNormal.Size() * 0.5;
				if (!FMath::IsFinite(Area) || Area <= 0) return {};
				Metrics.FinalAreaCm2 += Area;
				VertexNormals[Triangle.X] += FVector3f(FaceNormal);
				VertexNormals[Triangle.Y] += FVector3f(FaceNormal);
				VertexNormals[Triangle.Z] += FVector3f(FaceNormal);
			}
			for (int32 V = 0; V < VertexCount; ++V)
			{
				const FVertexID Vertex = Mesh.CreateVertex();
				Positions[Vertex] = Leaf.Points[V];
				const FVertexInstanceID Instance = Mesh.CreateVertexInstance(Vertex);
				Instances[V] = Instance;
				Normals[Instance] = VertexNormals[V].GetSafeNormal();
				if (Normals[Instance].IsNearlyZero()) return {};
				Uvs.Set(Instance, 0, Blade.Root);
				Uvs.Set(Instance, 1, FVector2f(0, 0));
				Uvs.Set(Instance, 2, FVector2f(Blade.Colour.R, Blade.Colour.G));
				Uvs.Set(Instance, 3, FVector2f(Blade.Colour.B, Blade.Seed));
				const float T = V == Tip ? 1.f : float(V / Columns) / Segments;
				Colours[Instance] = FVector4f(T, T, T, 1);
			}
			for (const FIntVector& Triangle : Triangles)
			{
				const FVector3f FaceNormal(Cross(Leaf, Triangle).GetSafeNormal());
				for (const int32 V : {Triangle.X, Triangle.Y, Triangle.Z})
				{
					Metrics.MinNormalWindingDot = FMath::Min(Metrics.MinNormalWindingDot, FVector3f::DotProduct(Normals[Instances[V]], FaceNormal));
				}
				Mesh.CreatePolygon(Group, {Instances[Triangle.X], Instances[Triangle.Y], Instances[Triangle.Z]});
			}
		}
		return Metrics;
	}

	/** A tuft of tapered, leaning blades, base at the origin, as geometry so it casts and takes light like turf. */
	/** Reads the growth map's mark for a wood's floor. Leaves `n` (mottle), `wood`, `leafy` and `turn` for what follows. */
	const TCHAR* EnvGenWoodFloor = TEXT(R"(#define H(q) frac(sin(dot(q,float2(127.1,311.7)))*43758.5453)
float2 mp=Here.xy/230.0; float2 i=floor(mp), f=frac(mp); f=f*f*(3-2*f);
float n=lerp(lerp(H(i),H(i+float2(1,0)),f.x),lerp(H(i+float2(0,1)),H(i+float2(1,1)),f.x),f.y);
// Where sward meets litter the line is ragged at the scale of a tuft and of a hand, not the growth map's soft blob.
float edge=0;
for(int o=0;o<2;o++){float2 q=Here.xy/(o==0?38.0:11.0); float2 j=floor(q), g=frac(q); g=g*g*(3-2*g);
  edge+=(lerp(lerp(H(j),H(j+float2(1,0)),g.x),lerp(H(j+float2(0,1)),H(j+float2(1,1)),g.x),g.y)-0.5)*(o==0?0.42:0.22);}
float wood=1-smoothstep(0.16,0.26,Growth.b+edge*saturate(Growth.b*8)*saturate((0.55-Growth.b)*8));
// Bare trodden places out in the open carry the same mark but for this.
float leafy=wood*(1-smoothstep(0.3,0.8,Growth.g));
// The scan lies one way in one patch and another in the next, cut along ragged edges, so its repeat never shows.
float2 tp=Here.xy/170.0+3.0; float2 ti=floor(tp), tf=frac(tp); tf=tf*tf*(3-2*tf);
float turn=smoothstep(0.46,0.54,lerp(lerp(H(ti),H(ti+float2(1,0)),tf.x),lerp(H(ti+float2(0,1)),H(ti+float2(1,1)),tf.x),tf.y)+edge*0.4);
#undef H
)");

	/** What grows or lies on a wood's floor besides leaves. Detailed enough to need Nanite, and placed only in shade. */
	bool OnWoodFloor(FName Variety)
	{
		return Variety == FName(TEXT("fern")) || Variety == FName(TEXT("seedling")) || Variety == FName(TEXT("herb")) || Variety == FName(TEXT("branch"))
			|| Variety == FName(TEXT("fallen"));
	}

	/** Everything that is not blades of grass: it keeps its own shape and takes no wear. */
	bool LiesFlat(FName Variety)
	{
		return OnWoodFloor(Variety) || Variety == FName(TEXT("broadleaf")) || Variety == FName(TEXT("litter"));
	}

	/** Fallen leaves and a twig or two, lying at every angle on top of the sward and curled as they dried. */
	void AddLitter(FMeshDescription& Description, FPolygonGroupID Group, const FTuftVariety& Variety, FRandomStream& Random)
	{
		FStaticMeshAttributes Attributes(Description);
		auto Positions = Attributes.GetVertexPositions();
		auto Normals = Attributes.GetVertexInstanceNormals();
		auto Uvs = Attributes.GetVertexInstanceUVs();
		auto Colours = Attributes.GetVertexInstanceColors();
		for (int32 Piece = 0; Piece < Variety.Blades; ++Piece)
		{
			const bool bTwig = Piece % 7 == 6;
			const float Around = Random.FRand() * 2 * PI, Facing = Random.FRand() * 2 * PI;
			const FVector2f At = FVector2f(FMath::Cos(Around), FMath::Sin(Around)) * FMath::Sqrt(Random.FRand()) * Variety.RadiusCm;
			const FVector3f Along = FVector3f(FMath::Cos(Facing), FMath::Sin(Facing), Random.FRandRange(-0.35f, 0.35f)).GetSafeNormal();
			const FVector3f Across = FVector3f(-Along.Y, Along.X, Random.FRandRange(-0.4f, 0.4f)).GetSafeNormal();
			const FVector3f Up = FVector3f::CrossProduct(Along, Across).GetSafeNormal();
			const float Width = Random.FRandRange(Variety.WidthMinCm, Variety.WidthMaxCm);
			const float Length = bTwig ? Width * Random.FRandRange(2.5f, 5.f) : Width * Random.FRandRange(1.2f, 1.7f);
			const float Half = bTwig ? 0.22f : Width / 2, Curl = bTwig ? 0.1f : Width * Random.FRandRange(0.08f, 0.35f);
			const FVector3f Centre(At.X, At.Y, Random.FRandRange(Variety.HeightMinCm, Variety.HeightMaxCm));
			// Ten times its own colour: rotted brown to dry tan, the odd one bleached and the odd one still yellowing.
			const float Age = Random.FRand();
			const float Kind = Random.FRand();
			const FLinearColor Own = bTwig ? FLinearColor(1.2f, 1.0f, 0.82f)
				: Kind > 0.97f ? FLinearColor(1.15f, 1.0f, 0.40f)
				: Kind > 0.88f ? FLinearColor(1.95f, 1.5f, 0.98f) * Random.FRandRange(0.8f, 1.0f)
				: FMath::Lerp(FLinearColor(0.85f, 0.54f, 0.34f), FLinearColor(1.95f, 1.32f, 0.80f), Age * Age) * Random.FRandRange(0.7f, 1.1f);
			const auto Vertex = [&](float T, float Side, float Lift)
			{
				const FVertexID Id = Description.CreateVertex();
				Positions[Id] = Centre + Along * ((T - 0.5f) * Length) + Across * (Side * Half) + Up * (Lift * Curl);
				const FVertexInstanceID Instance = Description.CreateVertexInstance(Id);
				Normals[Instance] = (FVector3f(0, 0, 1) + Across * (Side * -0.5f)).GetSafeNormal();
				Uvs.Set(Instance, 0, FVector2f(Side * 0.5f + 0.5f, T));
				Uvs.Set(Instance, 1, FVector2f(0, 0));
				Uvs.Set(Instance, 2, FVector2f(Own.R, Own.G));
				Uvs.Set(Instance, 3, FVector2f(Own.B, Age));
				const float Shade = Side == 0 ? 0.7f : 1.f;
				Colours[Instance] = FVector4f(Shade, Shade, Shade, 1);
				return Instance;
			};
			// Half a leaf's outline about its midrib: a plain oval, or lobed as an oak's. A twig is the oval drawn thin.
			static const TArray<FVector2f> Oval = {{0.f, 0.f}, {0.22f, 0.72f}, {0.5f, 1.f}, {0.8f, 0.55f}, {1.f, 0.f}};
			static const TArray<FVector2f> Lobed = {{0.f, 0.03f}, {0.12f, 0.12f}, {0.24f, 0.55f}, {0.33f, 0.24f}, {0.47f, 0.95f},
				{0.56f, 0.34f}, {0.71f, 0.85f}, {0.80f, 0.36f}, {0.91f, 0.42f}, {1.f, 0.f}};
			const TArray<FVector2f>& Outline = !bTwig && Random.FRand() < 0.45f ? Lobed : Oval;
			for (const float Side : {-1.f, 1.f})
			{
				for (int32 Step = 0; Step + 1 < Outline.Num(); ++Step)
				{
					const auto Rib = [&](int32 I) { return Vertex(Outline[I].X, 0, FMath::Square(Outline[I].X * 2 - 1)); };
					const auto Rim = [&](int32 I) { return Vertex(Outline[I].X, Side * Outline[I].Y, FMath::Square(Outline[I].X * 2 - 1) + Outline[I].Y); };
					// Both halves face up, so neither is lit as the underside.
					const auto Face = [&](FVertexInstanceID A, FVertexInstanceID B, FVertexInstanceID C) { Side > 0 ? Description.CreatePolygon(Group, {A, B, C}) : Description.CreatePolygon(Group, {A, C, B}); };
					if (Step > 0) Face(Rib(Step), Rim(Step), Rim(Step + 1));
					if (Step + 2 < Outline.Num()) Face(Rib(Step), Rim(Step + 1), Rib(Step + 1));
				}
			}
		}
	}

	/** One fern, seedling, herb or fallen branch, modelled leaf by leaf. Colours multiply the lawn's own green. */
	void AddFloorPlant(FMeshDescription& Description, FPolygonGroupID Group, const FTuftVariety& Variety, FRandomStream& Random)
	{
		FStaticMeshAttributes Attributes(Description);
		auto Positions = Attributes.GetVertexPositions();
		auto Normals = Attributes.GetVertexInstanceNormals();
		auto Uvs = Attributes.GetVertexInstanceUVs();
		auto Colours = Attributes.GetVertexInstanceColors();
		const auto Vertex = [&](const FVector3f& At, const FVector3f& Normal, const FLinearColor& Own, float Up, const FVector2f& Uv)
		{
			const FVertexID Id = Description.CreateVertex();
			Positions[Id] = At;
			const FVertexInstanceID Instance = Description.CreateVertexInstance(Id);
			Normals[Instance] = Normal.GetSafeNormal();
			Uvs.Set(Instance, 0, Uv);
			Uvs.Set(Instance, 1, FVector2f(0, 0));
			Uvs.Set(Instance, 2, FVector2f(Own.R, Own.G));
			Uvs.Set(Instance, 3, FVector2f(Own.B, 0.5f));
			Colours[Instance] = FVector4f(Up, Up, Up, 1);
			return Instance;
		};
		// A tapering tube through the points.
		const auto Stem = [&](const TArray<FVector3f>& Path, float Thick, float Thin, int32 Sides, const FLinearColor& Own, float UpFrom, float UpTo)
		{
			TArray<TArray<FVertexInstanceID>> Rings;
			for (int32 Point = 0; Point < Path.Num(); ++Point)
			{
				const float T = float(Point) / (Path.Num() - 1);
				const FVector3f Way = (Path[FMath::Min(Point + 1, Path.Num() - 1)] - Path[FMath::Max(Point - 1, 0)]).GetSafeNormal();
				const FVector3f Aside = FVector3f::CrossProduct(Way, FMath::Abs(Way.Z) > 0.8f ? FVector3f(1, 0, 0) : FVector3f(0, 0, 1)).GetSafeNormal();
				const FVector3f Over = FVector3f::CrossProduct(Aside, Way);
				TArray<FVertexInstanceID>& Ring = Rings.AddDefaulted_GetRef();
				const float Mottle = Random.FRandRange(0.7f, 1.2f);
				for (int32 Side = 0; Side <= Sides; ++Side)
				{
					const float Around = 2 * PI * (Side % Sides) / Sides;
					const FVector3f Out = Aside * FMath::Cos(Around) + Over * FMath::Sin(Around);
					// Bark is ridged: the ring is not quite round, and the same way along the stem.
					const float Ridge = Sides > 5 ? 1 + 0.14f * FMath::Sin(Around * 3 + 1.3f) : 1;
					Ring.Add(Vertex(Path[Point] + Out * (FMath::Lerp(Thick, Thin, T) * 0.5f * Ridge), Out, Own * (Mottle * (0.75f + 0.25f * Ridge)), FMath::Lerp(UpFrom, UpTo, T), FVector2f(float(Side) / Sides, T)));
				}
			}
			for (int32 Point = 0; Point + 1 < Rings.Num(); ++Point)
			{
				for (int32 Side = 0; Side < Sides; ++Side)
				{
					Description.CreatePolygon(Group, {Rings[Point][Side], Rings[Point][Side + 1], Rings[Point + 1][Side + 1]});
					Description.CreatePolygon(Group, {Rings[Point][Side], Rings[Point + 1][Side + 1], Rings[Point + 1][Side]});
				}
			}
		};
		const auto Face = [&](float Side, FVertexInstanceID A, FVertexInstanceID B, FVertexInstanceID C)
		{
			Side > 0 ? Description.CreatePolygon(Group, {A, B, C}) : Description.CreatePolygon(Group, {A, C, B});
		};
		// A leaf folded along its midrib and drooping to its tip.
		const auto Leaf = [&](const FVector3f& Base, const FVector3f& Along, float Length, float Width, float Droop, const FLinearColor& Own, float Up)
		{
			const FVector3f Aside = FVector3f::CrossProduct(FVector3f(0, 0, 1), Along).GetSafeNormal();
			const FVector3f Over = FVector3f::CrossProduct(Along, Aside).GetSafeNormal();
			const float Outline[][2] = {{0.f, 0.f}, {0.15f, 0.55f}, {0.38f, 1.f}, {0.62f, 0.82f}, {0.84f, 0.38f}, {1.f, 0.f}};
			for (const float Side : {-1.f, 1.f})
			{
				const auto At = [&](int32 I, bool bRim)
				{
					const float T = Outline[I][0], Reach = bRim ? Outline[I][1] : 0;
					const FVector3f Spot = Base + Along * (T * Length) + Aside * (Side * Reach * Width * 0.5f) + Over * (Reach * Width * 0.16f) - FVector3f(0, 0, Droop * Length * T * T);
					// Paler along the midrib, darker and a little uneven at the rim.
					return Vertex(Spot, Over - Aside * (Side * 0.35f) + Along * (Droop * T), Own * (bRim ? 0.88f : 1.12f), Up, FVector2f(Side * Reach * 0.5f + 0.5f, T));
				};
				for (int32 I = 0; I < 5; ++I)
				{
					// Both halves face up, so neither is lit as the underside.
					if (I > 0) Face(Side, At(I, false), At(I, true), At(I + 1, true));
					if (I < 4) Face(Side, At(I, false), At(I + 1, true), At(I + 1, false));
				}
			}
		};
		const auto Way = [](float Around, float Rise) { return FVector3f(FMath::Cos(Around) * FMath::Cos(Rise), FMath::Sin(Around) * FMath::Cos(Rise), FMath::Sin(Rise)); };
		const FLinearColor Bark(1.75f, 1.05f, 1.75f), Green(0.95f, 1.1f, 0.75f);
		if (Variety.Name == FName(TEXT("branch")))
		{
			const auto Limb = [&](const FVector3f& From, float Facing, float Length, float Thick, float Lift)
			{
				TArray<FVector3f> Path{From};
				constexpr int32 Joints = 7;
				for (int32 Joint = 0; Joint < Joints; ++Joint)
				{
					// Wood bends a little at every joint, and more at some.
					Facing += Random.FRandRange(-0.28f, 0.28f);
					const FVector3f Next = Path.Last() + Way(Facing, Lift + Random.FRandRange(-0.05f, 0.05f)) * (Length / Joints);
					Path.Add(FVector3f(Next.X, Next.Y, FMath::Max(Next.Z, Thick * 0.2f)));
				}
				Stem(Path, Thick, Thick * 0.3f, 7, FLinearColor(1, 1, 1) * Random.FRandRange(0.7f, 1.2f), 0.8f, 0.8f);
				return Path;
			};
			const float Length = Random.FRandRange(95.f, 130.f), Thick = Variety.WidthMaxCm, Facing = Random.FRand() * 2 * PI;
			const TArray<FVector3f> Main = Limb(-Way(Facing, 0) * (Length * 0.5f) + FVector3f(0, 0, Thick * 0.3f), Facing, Length, Thick, 0);
			for (int32 Fork = 0; Fork < Variety.Blades; ++Fork)
			{
				Limb(Main[2 + Fork], Facing + (Fork % 2 ? 1 : -1) * Random.FRandRange(0.5f, 0.95f), Length * Random.FRandRange(0.25f, 0.45f), Thick * Random.FRandRange(0.3f, 0.5f), Random.FRandRange(0.05f, 0.4f));
			}
			return;
		}
		if (Variety.Name == FName(TEXT("fern")))
		{
			const float Turn = Random.FRand() * 2 * PI;
			for (int32 Frond = 0; Frond < Variety.Blades; ++Frond)
			{
				const float Around = Turn + 2 * PI * (Frond + Random.FRandRange(-0.3f, 0.3f)) / Variety.Blades;
				const float Length = Random.FRandRange(Variety.HeightMinCm, Variety.HeightMaxCm) * 1.25f, Steep = Random.FRandRange(0.75f, 1.2f);
				const FLinearColor Own = FMath::Lerp(Green, FLinearColor(1.5f, 1.35f, 0.7f), FMath::Square(Random.FRand()) * 0.7f);
				// The frond climbs, arches over and hangs at the tip.
				constexpr int32 Steps = 17;
				TArray<FVector3f> Rib{FVector3f(0, 0, -1)};
				for (int32 Step = 1; Step <= Steps; ++Step)
				{
					const float T = float(Step) / Steps;
					Rib.Add(Rib.Last() + Way(Around + 0.12f * FMath::Sin(T * 3 + Frond), Steep - 1.55f * T * T) * (Length / Steps));
				}
				Stem(Rib, 0.42f, 0.1f, 3, Own * 0.75f, 0, 1);
				for (int32 Step = 3; Step <= Steps; ++Step)
				{
					const float T = float(Step) / Steps;
					const FVector3f Forward = (Rib[Step] - Rib[Step - 1]).GetSafeNormal();
					const FVector3f Aside = FVector3f::CrossProduct(FVector3f(0, 0, 1), Forward).GetSafeNormal();
					// Broadest a third of the way up, narrowing to a point.
					const float Reach = Variety.WidthMaxCm * 1.1f * FMath::Pow(FMath::Max(FMath::Sin(PI * FMath::Pow(T, 0.62f)), 0.06f), 0.8f);
					for (const float Side : {-1.f, 1.f})
					{
						const FVector3f Out = (Aside * Side + Forward * 0.42f - FVector3f(0, 0, 0.12f)).GetSafeNormal();
						Leaf(Rib[Step], Out, Reach * Random.FRandRange(0.88f, 1.08f), Length / Steps * 1.05f, 0.18f, Own * Random.FRandRange(0.85f, 1.1f), T);
					}
				}
			}
			return;
		}
		// A seedling carries its leaves in turn up a woody stem; a herb spreads them from the ground on stalks.
		const bool bWoody = Variety.Name == FName(TEXT("seedling"));
		const FLinearColor Own = bWoody ? FLinearColor(0.9f, 1.05f, 0.7f) : FLinearColor(0.75f, 1.0f, 0.8f);
		TArray<FVector3f> Trunk{FVector3f(0, 0, -1)};
		if (bWoody)
		{
			const float Facing = Random.FRand() * 2 * PI;
			for (int32 Step = 0; Step < 6; ++Step) Trunk.Add(Trunk.Last() + Way(Facing + Random.FRandRange(-0.8f, 0.8f), Random.FRandRange(1.1f, 1.5f)) * (Variety.HeightMaxCm / 6));
			Stem(Trunk, 0.5f, 0.18f, 5, Bark * 0.8f, 0, 1);
		}
		for (int32 Each = 0; Each < Variety.Blades; ++Each)
		{
			const float Around = Each * 2.4f + Random.FRandRange(-0.4f, 0.4f), T = float(Each + 1) / Variety.Blades;
			const float Width = Random.FRandRange(Variety.WidthMinCm, Variety.WidthMaxCm);
			const FVector3f From = bWoody ? Trunk[FMath::Clamp(2 + FMath::FloorToInt(T * 4), 2, 6)] : FVector3f(0, 0, -0.5f);
			const float Stalk = bWoody ? Random.FRandRange(1.f, 2.2f) : Random.FRandRange(Variety.HeightMinCm, Variety.HeightMaxCm);
			const float Rise = bWoody ? Random.FRandRange(0.2f, 0.7f) : Random.FRandRange(0.7f, 1.25f);
			const FVector3f To = From + Way(Around, Rise) * Stalk;
			Stem({From, (From + To) * 0.5f + FVector3f(0, 0, 0.1f * Stalk), To}, 0.22f, 0.14f, 3, Own * 0.9f, bWoody ? T : 0, 1);
			Leaf(To, Way(Around + Random.FRandRange(-0.3f, 0.3f), Random.FRandRange(-0.15f, 0.3f)), Width * (bWoody ? 1.9f : 1.35f), Width, Random.FRandRange(0.15f, 0.4f),
				FMath::Lerp(Own, FLinearColor(1.7f, 1.35f, 0.6f), FMath::Pow(Random.FRand(), 4.f)) * Random.FRandRange(0.85f, 1.12f), 1);
		}
	}

	UStaticMesh* MakeGrassTuft(UMaterial* Material, const FTuftVariety& Variety, const TArray<FLinearColor>& BladeColours, int32 Index, TArray<UPackage*>& Packages)
	{
		UStaticMesh* Mesh = NewAsset<UStaticMesh>(TEXT("SM_GrassTuft_") + Variety.Name.ToString(), Packages);
		FMeshDescription Description;
		FStaticMeshAttributes Attributes(Description);
		Attributes.Register();
		TVertexAttributesRef<FVector3f> Positions = Attributes.GetVertexPositions();
		TVertexInstanceAttributesRef<FVector3f> Normals = Attributes.GetVertexInstanceNormals();
		TVertexInstanceAttributesRef<FVector2f> Uvs = Attributes.GetVertexInstanceUVs();
		TVertexInstanceAttributesRef<FVector4f> Colours = Attributes.GetVertexInstanceColors();
		TPolygonGroupAttributesRef<FName> Slots = Attributes.GetPolygonGroupMaterialSlotNames();
		const FPolygonGroupID Group = Description.CreatePolygonGroup();
		Slots[Group] = FName(TEXT("Blade"));
		// The blade's own colour rides in the third and fourth UV channels (red and green, then blue): vertex colour is
		// 8 bits and holds how far up the blade a point is, and the mesh build writes its own unwrap into the second.
		const bool bNear = Variety.Name == FName(TEXT("near"));
		const bool bCuppedNear = bNear && Variety.BentShape.IsSet() && Variety.BentShape->Section.IsSet();
		Uvs.SetNumChannels(bNear || LiesFlat(Variety.Name) ? 4 : 5);
		FRandomStream Random(7 + Index);
		FRandomStream ShapeRandom(7919 + Index);
		float MaxVertexDistance = 0, MaxBladeDistance = 0, MaxSpan = 0;
		double ReferenceAreaSum = 0, RawAreaSum = 0, ActualAreaSum = 0;
		constexpr int32 Segments = 3;
		if (Variety.Name == FName(TEXT("litter")) || Variety.Name == FName(TEXT("fallen")))
		{
			AddLitter(Description, Group, Variety, ShapeRandom);
		}
		else if (OnWoodFloor(Variety.Name))
		{
			AddFloorPlant(Description, Group, Variety, ShapeRandom);
		}
		else if (LiesFlat(Variety.Name))
		{
			for (int32 Leaf = 0; Leaf < 3; ++Leaf)
			{
				const float Angle = Leaf * 2 * PI / 3;
				const FVector2f Direction(FMath::Cos(Angle), FMath::Sin(Angle));
				const FVector2f Across(-Direction.Y, Direction.X);
				const float Length = Variety.WidthMaxCm;
				const FVector2f Centre = Direction * Length;
				const auto Vertex = [&](const FVector2f& Point, float Height, float Shade)
				{
					const FVertexID Id = Description.CreateVertex();
					Positions[Id] = FVector3f(Point.X, Point.Y, Height);
					const FVertexInstanceID Instance = Description.CreateVertexInstance(Id);
					Normals[Instance] = FVector3f(0, 0, 1);
					Uvs.Set(Instance, 0, Point / (Length * 4) + FVector2f(0.5f));
					Uvs.Set(Instance, 1, FVector2f(0, 0));
					Uvs.Set(Instance, 2, FVector2f(0.85f, 1.05f));
					Uvs.Set(Instance, 3, FVector2f(0.8f, 0));
					Colours[Instance] = FVector4f(Shade, Shade, Shade, 1);
					return Instance;
				};
				const FVertexInstanceID Middle = Vertex(Centre, Variety.HeightMaxCm, 1);
				Description.CreatePolygon(Group, {Middle, Vertex(FVector2f(0, 0), 0, 0), Vertex(Centre + Across * 0.1f, Variety.HeightMaxCm, 0.8f)});
				for (int32 Edge = 0; Edge < 8; ++Edge)
				{
					const auto Rim = [&](int32 Step)
					{
						const float Around = Step * 2 * PI / 8;
						return Vertex(Centre + Direction * (Length * FMath::Cos(Around)) + Across * (Length * 0.65f * FMath::Sin(Around)), Variety.HeightMinCm, 0.5f);
					};
					Description.CreatePolygon(Group, {Middle, Rim(Edge), Rim(Edge + 1)});
				}
			}
		}
		TArray<FGrassBlade> Blades;
		for (int32 Blade = 0; Blade < Variety.Blades; ++Blade)
		{
			if (LiesFlat(Variety.Name))
			{
				break;
			}
			const float Around = Random.FRand() * 2 * PI;
			const FVector2f Root = FVector2f(FMath::Cos(Around), FMath::Sin(Around)) * FMath::Sqrt(Random.FRand()) * Variety.RadiusCm;
			const float Facing = Random.FRand() * 2 * PI;
			const FVector2f Along(FMath::Cos(Facing), FMath::Sin(Facing)), Across(-Along.Y, Along.X);
			float Height = Random.FRandRange(Variety.HeightMinCm, Variety.HeightMaxCm);
			const float Width = Random.FRandRange(Variety.WidthMinCm, Variety.WidthMaxCm) / 2;
			// Dealt in turn, so a tuft holds the colours in the equal shares they were measured in.
			FLinearColor Own = BladeColours.IsEmpty() ? FLinearColor::White : BladeColours[Blade % BladeColours.Num()];
			if (Blade % 13 == 0)
			{
				Own *= FLinearColor(1.10f, 0.94f, 0.72f);
			}
			float Lean = Random.FRandRange(0.15f, 1.35f) * Height;
			float Arch = Random.FRandRange(0.f, 0.55f);
			const float BladeSeed = Random.FRand();
			const double ReferenceUnitArea = BladeUnitArea(Height, Lean, Arch, Segments);
			const double ReferenceArea = Width * ReferenceUnitArea;
			if (bNear && Variety.BentShape.IsSet())
			{
				const FBentBladeShape& Shape = Variety.BentShape.GetValue();
				const float NominalHeight = Height;
				Height *= ShapeRandom.FRandRange(Shape.PeakHeightFactor.X, Shape.PeakHeightFactor.Y);
				Lean = NominalHeight * ShapeRandom.FRandRange(Shape.SpanHeightRatio.X, Shape.SpanHeightRatio.Y);
				Arch = ShapeRandom.FRandRange(Shape.Arch.X, Shape.Arch.Y);
			}
			ReferenceAreaSum += ReferenceArea;
			RawAreaSum += Width * BladeUnitArea(Height, Lean, Arch, Segments);
			Blades.Add(FGrassBlade{Root, Along, Across, Height, Width, Lean, Arch, BladeSeed, Own});
		}
		if (bCuppedNear)
		{
			const FNearSectionPrior& Section = Variety.BentShape->Section.GetValue();
			// New section draws follow the complete legacy shape pass, so existing leaf dimensions and seeds stay fixed.
			for (FGrassBlade& Blade : Blades)
			{
				const float Draw = ShapeRandom.FRand();
				const float Magnitude = FMath::Lerp(Section.TipTwistMagnitudeRad.X, Section.TipTwistMagnitudeRad.Y, Draw < 0.5f ? Draw * 2 : (Draw - 0.5f) * 2);
				Blade.TipTwistRad = Draw < 0.5f ? -Magnitude : Magnitude;
				Blade.CupDepthHalfWidth = ShapeRandom.FRandRange(Section.CupDepthHalfWidth.X, Section.CupDepthHalfWidth.Y);
			}
			const TOptional<FNearGeometryMetrics> Geometry = AppendCuppedNearTuft(Description, Group, Blades, ReferenceAreaSum);
			if (!Geometry.IsSet())
			{
				UE_LOG(LogEnvGen, Error, TEXT("near cup dimensions cannot produce finite positive-area float geometry with valid normals"));
				return nullptr;
			}
			const FNearGeometryMetrics& Metrics = Geometry.GetValue();
			ActualAreaSum = Metrics.FinalAreaCm2;
			MaxVertexDistance = Metrics.MaxVertexDistance;
			MaxBladeDistance = Metrics.MaxBladeDistance;
			MaxSpan = Metrics.MaxRootPlanarCm;
			UE_LOG(LogEnvGen, Display, TEXT("Near cup section: raw area %.6f cm2, scale %.6f, final peak %.4f cm, root reach %.4f cm, width %.4f cm, foot %.4f cm, minimum normal-winding dot %.6f"),
				Metrics.RawAreaCm2, Metrics.AreaScale, Metrics.MaxPeakCm, Metrics.MaxRootPlanarCm, Metrics.MaxWidthCm, Metrics.MinZCm, Metrics.MinNormalWindingDot);
		}
		else
		{
			const float TuftWidthScale = bNear && Variety.BentShape.IsSet() ? float(ReferenceAreaSum / RawAreaSum) : 1.f;
			for (const FGrassBlade& Blade : Blades)
			{
				const FVector2f& Root = Blade.Root;
				const FVector2f& Along = Blade.Along;
				const FVector2f& Across = Blade.Across;
				const float Height = Blade.Height, Lean = Blade.Lean, Arch = Blade.Arch, BladeSeed = Blade.Seed;
				const float Width = Blade.Width * TuftWidthScale;
				const FLinearColor& Own = Blade.Colour;
				const float Peak = BladeArchPeak(Arch);
				double ActualArea = 0;
				// Left and right edge vertices per level, and one at the tip.
				TArray<FVertexInstanceID> Left, Right;
				FVertexInstanceID Tip;
				const auto Add = [&](float T, float Side)
				{
					const float RootWidth = FMath::Lerp(0.2f, 1.f, FMath::Min(T * 4.f, 1.f));
					const FVector2f Plan = Root + Along * (Lean * T * T) + Across * (Side * Width * (1.f - T) * RootWidth);
					const FVertexID Vertex = Description.CreateVertex();
					// Keep the flat foot below the surface, including the blade material's small relief offset.
					Positions[Vertex] = FVector3f(Plan.X, Plan.Y, Height * (T + Arch * FMath::Sin(PI * T)) / Peak - 2.f * (1.f - T));
					const FVertexInstanceID Instance = Description.CreateVertexInstance(Vertex);
					Normals[Instance] = bNear ? FVector3f::ZeroVector : FVector3f(Along.X * 0.6f + Across.X * Side * 0.4f,
						Along.Y * 0.6f + Across.Y * Side * 0.4f, 1.f).GetSafeNormal();
					if (bNear)
					{
						MaxVertexDistance = FMath::Max(MaxVertexDistance, Positions[Vertex].Size());
						MaxBladeDistance = FMath::Max(MaxBladeDistance, (Positions[Vertex] - FVector3f(Root.X, Root.Y, 0)).Size());
					}
					Uvs.Set(Instance, 0, bNear ? Root : FVector2f(Side * 0.5f + 0.5f, T));
					Uvs.Set(Instance, 1, FVector2f(0.f, 0.f));
					Uvs.Set(Instance, 2, FVector2f(Own.R, Own.G));
					Uvs.Set(Instance, 3, FVector2f(Own.B, BladeSeed));
					if (!bNear) Uvs.Set(Instance, 4, Root);
					Colours[Instance] = FVector4f(T, T, T, 1.f);
					return Instance;
				};
				for (int32 Level = 0; Level < Segments; ++Level)
				{
					Left.Add(Add(float(Level) / Segments, -1.f));
					Right.Add(Add(float(Level) / Segments, 1.f));
				}
				Tip = Add(1.f, 0.f);
				const auto Triangle = [&](FVertexInstanceID A, FVertexInstanceID B, FVertexInstanceID C)
				{
					Description.CreatePolygon(Group, {A, B, C});
					if (bNear)
					{
						const FVector3f P = Positions[Description.GetVertexInstanceVertex(A)];
						const FVector3f Cross = FVector3f::CrossProduct(Positions[Description.GetVertexInstanceVertex(C)] - P, Positions[Description.GetVertexInstanceVertex(B)] - P);
						Normals[A] += Cross;
						Normals[B] += Cross;
						Normals[C] += Cross;
						ActualArea += Cross.Size() * 0.5;
					}
				};
				for (int32 Level = 0; Level < Segments - 1; ++Level)
				{
					Triangle(Left[Level], Right[Level], Right[Level + 1]);
					Triangle(Left[Level], Right[Level + 1], Left[Level + 1]);
				}
				Triangle(Left[Segments - 1], Right[Segments - 1], Tip);
				if (bNear)
				{
					for (int32 Level = 0; Level < Segments; ++Level)
					{
						Normals[Left[Level]] = Normals[Left[Level]].GetSafeNormal();
						Normals[Right[Level]] = Normals[Right[Level]].GetSafeNormal();
					}
					Normals[Tip] = Normals[Tip].GetSafeNormal();
					ActualAreaSum += ActualArea;
					MaxSpan = FMath::Max(MaxSpan, Lean);
				}
			}
		}
		Mesh->GetStaticMaterials().Add(FStaticMaterial(Material, FName(TEXT("Blade"))));
		if (OnWoodFloor(Variety.Name))
		{
			Mesh->SetNumSourceModels(1);
			Mesh->GetSourceModel(0).BuildSettings.bRecomputeNormals = false;
			Mesh->GetNaniteSettings().bEnabled = true;
			Mesh->GetNaniteSettings().ShapePreservation = ENaniteShapePreservation::PreserveArea;
			float Furthest = 0;
			for (const FVertexID Id : Description.Vertices().GetElementIDs())
			{
				Furthest = FMath::Max(Furthest, Positions[Id].Size());
			}
			// Drawn into the root before it is culled, so a point may move as far as it stands from it.
			Material->MaxWorldPositionOffsetDisplacement = Furthest * Variety.ScaleMax * 1.3f + 12;
			UMaterialEditingLibrary::RecompileMaterial(Material);
		}
		if (bNear)
		{
			Mesh->SetNumSourceModels(1);
			Mesh->GetSourceModel(0).BuildSettings.bRecomputeNormals = false;
			FMeshNaniteSettings& Nanite = Mesh->GetNaniteSettings();
			Nanite.bEnabled = true;
			Nanite.ShapePreservation = ENaniteShapePreservation::PreserveArea;
			// UV0 stores a blade root, not a surface coordinate that can be interpolated between leaves.
			Nanite.bLerpUVs = false;
		}
		UStaticMesh::FBuildMeshDescriptionsParams Params;
		Params.bBuildSimpleCollision = false;
		// A full build, not a fast one: on 5.8.4 the engine builds a fast-built tuft's instances and draws none of
		// them in a level without Nanite foliage (gates/grass-drawn.ps1). What the fast build leaves out is not known.
		Params.bFastBuild = false;
		if (bNear)
		{
			// Collapse is bounded about the tuft origin; growth is bounded about each blade root.
			Material->MaxWorldPositionOffsetDisplacement = FMath::Max(MaxVertexDistance * Variety.ScaleMax + 5, MaxBladeDistance * Variety.ScaleMax + 6) + 1;
			UMaterialEditingLibrary::RecompileMaterial(Material);
			UE_LOG(LogEnvGen, Display, TEXT("Near canopy shape: reference area %.6f cm2, actual area %.6f cm2, total relative error %.8f, max span %.4f cm, max WPO %.4f cm, source vertices %d, triangle polygons %d"),
				ReferenceAreaSum, ActualAreaSum, FMath::Abs(ActualAreaSum / ReferenceAreaSum - 1), MaxSpan, Material->MaxWorldPositionOffsetDisplacement, Description.Vertices().Num(), Description.Polygons().Num());
		}
		Mesh->BuildFromMeshDescriptions({&Description}, Params);
		return Mesh;
	}

	/**
	 * The blade's material: the grass class's own colour (its mean photo colour times the albedo scale), darker at the
	 * root and lighter at the tip, and a little different from tuft to tuft.
	 */
	UMaterial* MakeBladeMaterial(UTexture2D* Macro, UTexture2D* Growth, UTexture2D* Condition, UTexture2D* NearCondition, UTexture2D* RootBoundary, UTexture2D* FallbackWeights, UTexture2D* StreetscapeMask, const FLawnTextures& Lawn, const FManifest& Manifest, const FTuftVariety& Variety, TArray<UPackage*>& Packages)
	{
		UMaterial* Material = NewAsset<UMaterial>(TEXT("M_GrassBlade_") + Variety.Name.ToString(), Packages);
		Material->TwoSided = true;
		Material->bUsedWithInstancedStaticMeshes = true;
		if (Variety.Name == FName(TEXT("near")))
		{
			Material->SetUsageByFlag(MATUSAGE_Nanite, true);
		}
		// The ground's own colour under the blade: the macro map read at the blade's place, as the ground reads it. Along
		// the landscape's axes (north, east) one tile is one repeat, from its south-west corner.
		UMaterialExpressionWorldPosition* Place = Node<UMaterialExpressionWorldPosition>(Material, -1100, -100);
		Place->WorldPositionShaderOffset = WPT_ExcludeAllShaderOffsets;
		UMaterialExpressionComponentMask* Plan = Node<UMaterialExpressionComponentMask>(Material, -950, -100);
		Plan->Input.Connect(0, Place);
		Plan->R = true;
		Plan->G = true;
		Plan->B = false;
		Plan->A = false;
		UMaterialExpressionAdd* FromCorner = Node<UMaterialExpressionAdd>(Material, -800, -100);
		FromCorner->A.Connect(0, Plan);
		FromCorner->ConstB = float(Manifest.TileSizeCm / 2);
		UMaterialExpressionMultiply* Coords = Node<UMaterialExpressionMultiply>(Material, -650, -100);
		Coords->A.Connect(0, FromCorner);
		Coords->ConstB = float(1.0 / Manifest.TileSizeCm);
		UMaterialExpressionConstant3Vector* Origin = Node<UMaterialExpressionConstant3Vector>(Material, -1100, 1150);
		Origin->Constant = FLinearColor(0, 0, 0);
		UMaterialExpressionTransformPosition* Root = Node<UMaterialExpressionTransformPosition>(Material, -900, 1150);
		Root->Input.Connect(0, Origin);
		Root->TransformSourceType = Variety.Name == FName(TEXT("near")) || OnWoodFloor(Variety.Name) ? TRANSFORMPOSSOURCE_Instance : TRANSFORMPOSSOURCE_Local;
		Root->TransformType = TRANSFORMPOSSOURCE_World;
		UMaterialExpression* BladeRoot = Root;
		if (!LiesFlat(Variety.Name))
		{
			UMaterialExpressionTextureCoordinate* BladeRootUv = Node<UMaterialExpressionTextureCoordinate>(Material, -1500, 1600);
			// Nanite supports four UV channels; near roots use the otherwise unread surface UV0.
			BladeRootUv->CoordinateIndex = Variety.Name == FName(TEXT("near")) ? 0 : 4;
			UMaterialExpressionTransformPosition* PerBladeRoot = Node<UMaterialExpressionTransformPosition>(Material, -1300, 1600);
			UMaterialExpressionAppendVector* LocalRoot = Node<UMaterialExpressionAppendVector>(Material, -1400, 1600);
			LocalRoot->A.Connect(0, BladeRootUv);
			LocalRoot->B.Connect(0, Node<UMaterialExpressionConstant>(Material, -1500, 1700));
			PerBladeRoot->Input.Connect(0, LocalRoot);
			PerBladeRoot->TransformSourceType = Variety.Name == FName(TEXT("near")) ? TRANSFORMPOSSOURCE_Instance : TRANSFORMPOSSOURCE_Local;
			PerBladeRoot->TransformType = TRANSFORMPOSSOURCE_World;
			BladeRoot = PerBladeRoot;
		}
		UMaterialExpressionCustom* RootCoords = Node<UMaterialExpressionCustom>(Material, -1100, 1600);
		RootCoords->OutputType = CMOT_Float2;
		RootCoords->Inputs.Empty();
		FCustomInput& RootInput = RootCoords->Inputs.AddDefaulted_GetRef();
		RootInput.InputName = TEXT("Root");
		RootInput.Input.Connect(0, BladeRoot);
		RootCoords->Code = FString::Printf(TEXT("return (Root.xy+%.6f)/%.6f;"), Manifest.TileSizeCm / 2, Manifest.TileSizeCm);
		UMaterialExpressionVertexInterpolator* ColourCoords = Node<UMaterialExpressionVertexInterpolator>(Material, -650, -300);
		ColourCoords->Input.Connect(0, RootCoords);
		UMaterialExpressionTextureSample* Ground = Node<UMaterialExpressionTextureSample>(Material, -500, -100);
		Ground->Texture = Macro;
		Ground->SamplerType = SAMPLERTYPE_Color;
		Ground->SamplerSource = SSM_Wrap_WorldGroupSettings;
		Ground->Coordinates.Connect(0, Coords);
		UMaterialExpressionMultiply* Albedo = Node<UMaterialExpressionMultiply>(Material, -350, -100);
		Albedo->A.Connect(0, Ground);
		Albedo->ConstB = Manifest.AlbedoScale;
		UMaterialExpressionCameraPositionWS* ColourEye = Node<UMaterialExpressionCameraPositionWS>(Material, -800, -750);
		UMaterialExpression* CanopyUp = nullptr;
		if (Variety.Name == FName(TEXT("clump")) || Variety.Name == FName(TEXT("tall")))
		{
			UMaterialExpressionConstant3Vector* LocalUp = Node<UMaterialExpressionConstant3Vector>(Material, -1200, -850);
			LocalUp->Constant = FLinearColor(0, 0, 1);
			UMaterialExpressionTransform* WorldUp = Node<UMaterialExpressionTransform>(Material, -1000, -850);
			WorldUp->Input.Connect(0, LocalUp);
			WorldUp->TransformSourceType = TRANSFORMSOURCE_Local;
			WorldUp->TransformType = TRANSFORM_World;
			CanopyUp = WorldUp;
		}
		UMaterialExpression* LawnBlend = LawnFarBlend(Material, Place, ColourEye, CanopyUp, Manifest.Turf);
		UMaterialExpression* FieldAlbedo = LawnSurface(Material, Albedo, Albedo, Lawn, ColourCoords, LawnBlend, Manifest, true, true);
		if (Variety.Name == FName(TEXT("branch")))
		{
			// Dead wood is the colour of bark wherever it falls, not of the grass about it.
			UMaterialExpressionConstant3Vector* Wood = Node<UMaterialExpressionConstant3Vector>(Material, -350, -250);
			Wood->Constant = FLinearColor(0.125f, 0.105f, 0.086f);
			FieldAlbedo = Wood;
		}
		if (Variety.Name == FName(TEXT("litter")) || Variety.Name == FName(TEXT("fallen")))
		{
			// So are fallen leaves their own colour, which the mesh carries tenfold. Up close a leaf has a midrib, side
			// veins, blotches where it has begun to rot and a darker, drier rim.
			UMaterialExpressionCustom* Dead = Node<UMaterialExpressionCustom>(Material, -350, -250);
			Dead->OutputType = CMOT_Float3;
			Dead->Inputs.Empty();
			UMaterialExpressionTextureCoordinate* LeafUv = Node<UMaterialExpressionTextureCoordinate>(Material, -500, -250);
			UMaterialExpressionTextureCoordinate* LeafAge = Node<UMaterialExpressionTextureCoordinate>(Material, -500, -200);
			LeafAge->CoordinateIndex = 3;
			for (const auto& Pair : {TPair<const TCHAR*, UMaterialExpression*>(TEXT("Uv"), LeafUv), TPair<const TCHAR*, UMaterialExpression*>(TEXT("Seed"), LeafAge)})
			{
				FCustomInput& In = Dead->Inputs.AddDefaulted_GetRef();
				In.InputName = Pair.Key;
				In.Input.Connect(0, Pair.Value);
			}
			Dead->Code = TEXT(R"(#define H(q) frac(sin(dot(q,float2(127.1,311.7)))*43758.5453)
#define VN(p,o) { float2 i=floor(p), f=frac(p); f=f*f*(3-2*f); o=lerp(lerp(H(i),H(i+float2(1,0)),f.x),lerp(H(i+float2(0,1)),H(i+float2(1,1)),f.x),f.y); }
float side=abs(Uv.x*2-1);
float big; VN(Uv*float2(3.0,4.5)+Seed.y*91.0,big); float small; VN(Uv*float2(11.0,17.0)+Seed.y*53.0,small);
#undef VN
#undef H
float rib=1-smoothstep(0.03,0.09,side);
float vein=(1-smoothstep(0.05,0.16,abs(frac((Uv.y-side*0.22)*8)-0.5)))*(1-side);
float blotch=smoothstep(0.35,0.75,big*0.65+small*0.35);
float tone=lerp(1.18,0.52,blotch)*(0.86+0.28*small)*(1+0.38*rib+0.20*vein)*lerp(1,0.68,smoothstep(0.65,1.0,side));
return 0.1*tone*lerp(float3(1.04,1.0,0.94),float3(0.96,0.98,1.05),blotch);)");
			FieldAlbedo = Dead;
		}

		// The mesh's vertex colour is how far up the blade the point is: 0 at the root, 1 at the tip.
		UMaterialExpressionVertexColor* Along = Node<UMaterialExpressionVertexColor>(Material, -800, 400);
		UMaterialExpressionLinearInterpolate* Shade = Node<UMaterialExpressionLinearInterpolate>(Material, -650, 400);
		Shade->ConstA = Manifest.Turf.RootShade;
		Shade->ConstB = Manifest.Turf.TipShade;
		Shade->Alpha.Connect(1, Along);
		UMaterialExpressionPerInstanceRandom* Random = Node<UMaterialExpressionPerInstanceRandom>(Material, -800, 550);
		UMaterialExpressionLinearInterpolate* Tuft = Node<UMaterialExpressionLinearInterpolate>(Material, -650, 550);
		Tuft->ConstA = 0.95f;
		Tuft->ConstB = 1.05f;
		Tuft->Alpha.Connect(0, Random);
		UMaterialExpressionMultiply* Lit = Node<UMaterialExpressionMultiply>(Material, -350, 100);
		Lit->A.Connect(0, FieldAlbedo);
		Lit->B.Connect(0, Shade);
		UMaterialExpressionMultiply* OfTuft = Node<UMaterialExpressionMultiply>(Material, -200, 100);
		OfTuft->A.Connect(0, Lit);
		OfTuft->B.Connect(0, Tuft);
		// The blade's own colour, from the mesh: red and green in the third UV channel, blue and a stable blade seed in the fourth.
		UMaterialExpressionTextureCoordinate* RedGreen = Node<UMaterialExpressionTextureCoordinate>(Material, -500, 650);
		RedGreen->CoordinateIndex = 2;
		UMaterialExpressionTextureCoordinate* BlueUv = Node<UMaterialExpressionTextureCoordinate>(Material, -500, 750);
		BlueUv->CoordinateIndex = 3;
		UMaterialExpressionComponentMask* Blue = Node<UMaterialExpressionComponentMask>(Material, -350, 750);
		Blue->Input.Connect(0, BlueUv);
		Blue->R = true;
		Blue->G = false;
		Blue->B = false;
		Blue->A = false;
		UMaterialExpressionAppendVector* Own = Node<UMaterialExpressionAppendVector>(Material, -200, 700);
		Own->A.Connect(0, RedGreen);
		Own->B.Connect(0, Blue);
		UMaterialExpressionMultiply* Colour = Node<UMaterialExpressionMultiply>(Material, -50, 100);
		Colour->A.Connect(0, OfTuft);
		Colour->B.Connect(0, Own);
		// Thin blades pass light: lit from behind they glow with their own colour rather than going black.
		Material->SetShadingModel(MSM_TwoSidedFoliage);
		UMaterialExpression* Substrate = LawnSurface(Material, Albedo, Albedo, Lawn, ColourCoords, LawnBlend, Manifest, false, true);
		UMaterialExpressionCustom* RootColour = Node<UMaterialExpressionCustom>(Material, 50, 50);
		RootColour->OutputType = CMOT_Float3;
		RootColour->Inputs.Empty();
		for (const auto& Pair : {TPair<const TCHAR*, UMaterialExpression*>(TEXT("Blade"), Colour),
			TPair<const TCHAR*, UMaterialExpression*>(TEXT("Ground"), Substrate),
			TPair<const TCHAR*, UMaterialExpression*>(TEXT("Along"), Along)})
		{
			FCustomInput& Input = RootColour->Inputs.AddDefaulted_GetRef();
			Input.InputName = Pair.Key;
			Input.Input.Connect(0, Pair.Value);
		}
		if (!LiesFlat(Variety.Name))
		{
			// Colour goes by patches too: some lush and blue-green, some yellowed, some half dead. Worked out at the root.
			UMaterialExpressionCustom* PatchTone = Node<UMaterialExpressionCustom>(Material, -650, -450);
			PatchTone->OutputType = CMOT_Float2;
			PatchTone->Inputs.Empty();
			FCustomInput& RootAt = PatchTone->Inputs.AddDefaulted_GetRef();
			RootAt.InputName = TEXT("Root");
			RootAt.Input.Connect(0, BladeRoot);
			PatchTone->Code = TEXT(R"(#define H(q) frac(sin(dot(q,float2(127.1,311.7)))*43758.5453)
#define VN(p,o) { float2 i=floor(p), f=frac(p); f=f*f*(3-2*f); o=lerp(lerp(H(i),H(i+float2(1,0)),f.x),lerp(H(i+float2(0,1)),H(i+float2(1,1)),f.x),f.y); }
float a; VN(Root.xy/38.0,a); float b; VN(Root.xy/210.0+9.0,b); float c; VN(Root.xy/47.0+71.0,c); float d; VN(Root.xy/540.0+33.0,d);
#undef VN
#undef H
return float2(a*0.55+b*0.45,smoothstep(0.62,0.86,c*0.55+d*0.45));)");
			UMaterialExpressionVertexInterpolator* ToneAt = Node<UMaterialExpressionVertexInterpolator>(Material, -500, -450);
			ToneAt->Input.Connect(0, PatchTone);
			FCustomInput& ToneInput = RootColour->Inputs.AddDefaulted_GetRef();
			ToneInput.InputName = TEXT("Tone");
			ToneInput.Input.Connect(0, ToneAt);
			RootColour->Code = TEXT("float3 tint=lerp(float3(0.74,0.84,0.86),float3(1.26,1.14,0.96),Tone.x); float luma=dot(Blade,float3(0.3,0.6,0.1)); float3 own=lerp(Blade*tint,luma*float3(1.75,1.35,0.72),Tone.y*0.65); return lerp(Ground,own,smoothstep(0,0.25,Along.r));");
		}
		else RootColour->Code = TEXT("return lerp(Ground,Blade,smoothstep(0,0.25,Along.r));");
		UMaterialEditingLibrary::ConnectMaterialProperty(RootColour, TEXT(""), MP_BaseColor);
		UMaterialExpressionMultiply* Transmitted = Node<UMaterialExpressionMultiply>(Material, 100, 150);
		Transmitted->A.Connect(0, RootColour);
		// Light comes through the thin upper blade, not the sheath at its foot.
		UMaterialExpressionCustom* Thin = Node<UMaterialExpressionCustom>(Material, 0, 200);
		Thin->OutputType = CMOT_Float1;
		Thin->Inputs.Empty();
		FCustomInput& ThinAlong = Thin->Inputs.AddDefaulted_GetRef();
		ThinAlong.InputName = TEXT("Along");
		ThinAlong.Input.Connect(0, Along);
		Thin->Code = TEXT("return lerp(0.12,0.62,smoothstep(0.05,0.65,Along.r));");
		Transmitted->B.Connect(0, Thin);
		UMaterialEditingLibrary::ConnectMaterialProperty(Transmitted, TEXT(""), MP_SubsurfaceColor);
		UMaterialExpressionLinearInterpolate* Occlusion = Node<UMaterialExpressionLinearInterpolate>(Material, 100, 250);
		Occlusion->ConstA = 0.4f;
		Occlusion->ConstB = 1.f;
		Occlusion->Alpha.Connect(1, Along);
		UMaterialEditingLibrary::ConnectMaterialProperty(Occlusion, TEXT(""), MP_AmbientOcclusion);
		UMaterialExpression* Specular = MattWithDistance(Material, Place, ColourEye, 0.25f, 0.05f, 400, 4000, 100, 350, 0.08f);
		UMaterialEditingLibrary::ConnectMaterialProperty(Specular, TEXT(""), MP_Specular);
		Material->bTangentSpaceNormal = false;
		UMaterialExpressionVertexNormalWS* BladeNormal = Node<UMaterialExpressionVertexNormalWS>(Material, -500, 200);
		UMaterialExpressionCustom* RoundedNormal = Node<UMaterialExpressionCustom>(Material, -200, 200);
		RoundedNormal->OutputType = CMOT_Float3;
		RoundedNormal->Inputs.Empty();
		FCustomInput& VertexNormal = RoundedNormal->Inputs.AddDefaulted_GetRef();
		VertexNormal.InputName = TEXT("N");
		VertexNormal.Input.Connect(0, BladeNormal);
		// Keep the near leaves' authored light response; retain the distant canopy's existing lighting.
		// Each near blade catches the light its own way; with distance they come to share their clump's soft light,
		// which is what the eye sees there and does not sparkle.
		for (const auto& Pair : {TPair<const TCHAR*, UMaterialExpression*>(TEXT("Here"), Place), TPair<const TCHAR*, UMaterialExpression*>(TEXT("Eye"), ColourEye)})
		{
			FCustomInput& Input = RoundedNormal->Inputs.AddDefaulted_GetRef();
			Input.InputName = Pair.Key;
			Input.Input.Connect(0, Pair.Value);
		}
		RoundedNormal->Code = Variety.Name == FName(TEXT("near"))
			? TEXT("float3 n=normalize(N), soft=n; soft.z=abs(soft.z); soft=normalize(lerp(float3(0,0,1),soft,0.45)); return normalize(lerp(n,soft,smoothstep(250,1100,distance(Here,Eye))));")
			: TEXT("float3 n=normalize(N); n.z=abs(n.z); return normalize(lerp(float3(0,0,1),n,0.45));");
		UMaterialEditingLibrary::ConnectMaterialProperty(RoundedNormal, TEXT(""), MP_Normal);
		// A blade is waxy above and dull at the foot, streaked along its length, and each a little different.
		UMaterialExpressionCustom* Roughness = Node<UMaterialExpressionCustom>(Material, -200, 300);
		Roughness->OutputType = CMOT_Float1;
		Roughness->Inputs.Empty();
		for (const auto& Pair : {TPair<const TCHAR*, UMaterialExpression*>(TEXT("Here"), Place), TPair<const TCHAR*, UMaterialExpression*>(TEXT("Eye"), ColourEye),
			TPair<const TCHAR*, UMaterialExpression*>(TEXT("Along"), Along), TPair<const TCHAR*, UMaterialExpression*>(TEXT("Seed"), Random)})
		{
			FCustomInput& Input = Roughness->Inputs.AddDefaulted_GetRef();
			Input.InputName = Pair.Key;
			Input.Input.Connect(0, Pair.Value);
		}
		Roughness->Code = TEXT("float own=frac(Seed*7.31); return lerp(lerp(0.72,0.40+0.16*own,smoothstep(0.1,0.7,Along.r)),0.72,smoothstep(300,1500,distance(Here,Eye)));");
		UMaterialEditingLibrary::ConnectMaterialProperty(Roughness, TEXT(""), MP_Roughness);
		if (Growth)
		{
			UMaterialExpressionWorldPosition* Here = Node<UMaterialExpressionWorldPosition>(Material, -1100, 900);
			Here->WorldPositionShaderOffset = WPT_ExcludeAllShaderOffsets;
			UMaterialExpressionCameraPositionWS* Eye = Node<UMaterialExpressionCameraPositionWS>(Material, -1100, 1000);
			UMaterialExpressionTextureSample* GrowthAt = Node<UMaterialExpressionTextureSample>(Material, -900, 1300);
			GrowthAt->Texture = Growth;
			GrowthAt->SamplerType = SAMPLERTYPE_LinearColor;
			GrowthAt->Coordinates.Connect(0, Coords);
			GrowthAt->MipValueMode = TMVM_MipLevel;
			GrowthAt->ConstMipValue = 0;
			UMaterialExpressionTextureSample* ConditionAt = Node<UMaterialExpressionTextureSample>(Material, -900, 1400);
			ConditionAt->Texture = Variety.Name == FName(TEXT("near")) && NearCondition ? NearCondition : (Condition ? Condition : Growth);
			ConditionAt->SamplerType = SAMPLERTYPE_LinearColor;
			ConditionAt->Coordinates.Connect(0, RootCoords);
			ConditionAt->MipValueMode = TMVM_MipLevel;
			ConditionAt->ConstMipValue = 0;
			UMaterialExpressionCustom* DeadCoords = Node<UMaterialExpressionCustom>(Material, -900, 1550);
			DeadCoords->OutputType = CMOT_Float2;
			DeadCoords->Inputs.Empty();
			FCustomInput& DeadRoot = DeadCoords->Inputs.AddDefaulted_GetRef();
			DeadRoot.InputName = TEXT("Root");
			DeadRoot.Input.Connect(0, BladeRoot);
			DeadCoords->Code = FString::Printf(TEXT("return (Root.xy+%.6f)/%.6f;"), Manifest.TileSizeCm / 2, Lawn.RepeatCm);
			UMaterialExpressionTextureSample* DeadAt = Node<UMaterialExpressionTextureSample>(Material, -650, 1550);
			DeadAt->Texture = Lawn.DeadMasks ? Lawn.DeadMasks : Growth;
			DeadAt->SamplerType = SAMPLERTYPE_LinearColor;
			DeadAt->SamplerSource = SSM_Wrap_WorldGroupSettings;
			DeadAt->Coordinates.Connect(0, DeadCoords);
			DeadAt->MipValueMode = TMVM_MipLevel;
			DeadAt->ConstMipValue = 0;
			UMaterialExpressionCustom* Offset = Node<UMaterialExpressionCustom>(Material, -200, 1050);
			Offset->OutputType = CMOT_Float3;
			const auto Input = [&](const TCHAR* Name, UMaterialExpression* Expression, int32 OutputIndex = 0)
			{
				FCustomInput& In = Offset->Inputs.AddDefaulted_GetRef();
				In.InputName = Name;
				In.Input.Connect(OutputIndex, Expression);
			};
			Offset->Inputs.Empty();
			Input(TEXT("Here"), Here);
			Input(TEXT("Root"), Root);
			Input(TEXT("BladeRoot"), BladeRoot);
			Input(TEXT("Eye"), Eye);
			Input(TEXT("Growth"), GrowthAt);
			Input(TEXT("Condition"), ConditionAt);
			Input(TEXT("DeadMasks"), DeadAt);
			Input(TEXT("Along"), Along);
			Input(TEXT("Random"), Random);
			Input(TEXT("Seed"), BlueUv);
			Input(TEXT("Time"), Node<UMaterialExpressionTime>(Material, -1100, 1500));
			Input(TEXT("WindSpeed"), LiveCondition(Material, TEXT("WindSpeed"), -1100, 1550));
			Input(TEXT("WindDirX"), LiveCondition(Material, TEXT("WindDirX"), -1100, 1600));
			Input(TEXT("WindDirY"), LiveCondition(Material, TEXT("WindDirY"), -1100, 1650));
			FString Fade = Variety.Name == FName(TEXT("near"))
				? FString::Printf(TEXT("1-smoothstep(%.3f,%.3f,distance(Root,Eye))"), float(Variety.StartCullCm), float(Variety.EndCullCm))
				: Variety.AppearFullCm > Variety.AppearFromCm
				? FString::Printf(TEXT("saturate((distance(Here, Eye) - %.3f) / %.3f)"), Variety.AppearFromCm, Variety.AppearFullCm - Variety.AppearFromCm)
				: TEXT("1.0");
			if (Variety.Name != FName(TEXT("near")))
			{
				// Each tuft sinks away at a distance of its own, spread over the variety's whole fading range, so the
				// grass thins out and no line shows where it ends.
				Fade = FString::Printf(TEXT("(%s)*(1-smoothstep(0.82,1.0,distance(Root,Eye)/lerp(%.3f,%.3f,sqrt(Random))))"), *Fade,
					float(Variety.StartCullCm), float(Variety.EndCullCm) * 0.98f);
			}
			float SteepFadeEndCm = float(Variety.EndCullCm);
			for (const FTuftVariety& Clump : Manifest.Turf.Varieties)
			{
				if (Clump.Name == FName(TEXT("clump")) && Clump.AppearFullCm > Variety.StartCullCm && Clump.AppearFullCm < Variety.EndCullCm) SteepFadeEndCm = Clump.AppearFullCm;
			}
			if (Variety.Name == FName(TEXT("near")) && Manifest.Turf.GrazingViewSineEnd > Manifest.Turf.GrazingViewSineStart
				&& SteepFadeEndCm < Variety.EndCullCm)
			{
				UMaterialExpressionConstant3Vector* LocalUp = Node<UMaterialExpressionConstant3Vector>(Material, -1500, 1700);
				LocalUp->Constant = FLinearColor(0, 0, 1);
				UMaterialExpressionTransformPosition* UpPoint = Node<UMaterialExpressionTransformPosition>(Material, -1300, 1700);
				UpPoint->Input.Connect(0, LocalUp);
				UpPoint->TransformSourceType = TRANSFORMPOSSOURCE_Instance;
				UpPoint->TransformType = TRANSFORMPOSSOURCE_World;
				UMaterialExpressionSubtract* SurfaceUp = Node<UMaterialExpressionSubtract>(Material, -1100, 1700);
				SurfaceUp->A.Connect(0, UpPoint);
				SurfaceUp->B.Connect(0, Root);
				Input(TEXT("SurfaceUp"), SurfaceUp);
				Fade = FString::Printf(TEXT("lerp(1-smoothstep(%.3f,%.3f,reach),sqrt(saturate(1-smoothstep(%.3f,%.3f,reach))),1-smoothstep(%.6f,%.6f,saturate(dot(normalize(SurfaceUp),(Eye-Root)/max(reach,1)))))"),
					float(Variety.StartCullCm), SteepFadeEndCm, SteepFadeEndCm, float(Variety.EndCullCm),
					Manifest.Turf.GrazingViewSineStart, Manifest.Turf.GrazingViewSineEnd);
			}
			const FString StatureSpread = LiesFlat(Variety.Name)
				? TEXT("lerp(0.75,1.25,Random)")
				: TEXT("lerp(0.85,1.2,frac(Seed.g+Random*1.61803399))");
			FString WornShape;
			if (Condition && Lawn.DeadMasks && !Manifest.Turf.FieldMix.IsEmpty() && !LiesFlat(Variety.Name))
			{
				WornShape = FString::Printf(TEXT("float dead=lerp(lerp(DeadMasks.r,DeadMasks.g,Condition.r),DeadMasks.b,Condition.g); float close=1-smoothstep(%.3f,%.3f,reach); stature*=lerp(1,lerp(1,%.6f,Condition.r*dead),close);\n"), Manifest.Turf.CalibrationFadeStartCm, Manifest.Turf.CalibrationFadeEndCm, Manifest.Turf.DryHeightRatio);
				if (Variety.Name == FName(TEXT("tall"))) WornShape += FString::Printf(TEXT("stature*=lerp(1,%.6f,Condition.g*close);\n"), Manifest.Turf.EdgeMowingHeightRatio);
			}
			if (!LiesFlat(Variety.Name))
			{
				// Under trees grass is no lawn: it stands in separate tufts, longer in the blade, with leaves lying between.
				Input(TEXT("Woods"), GrowthAt, 4);
				WornShape += TEXT(R"(float wooded=smoothstep(0.3,0.8,Woods);
[branch] if (wooded>0.01) {
  float2 tq=BladeRoot.xy/58.0+0.3*float2(sin(BladeRoot.y/37.0),sin(BladeRoot.x/31.0)), tc=floor(tq); float tuft=0;
  for(int ty=-1;ty<=1;ty++) for(int tx=-1;tx<=1;tx++) {
    float2 at=tc+float2(tx,ty);
    float3 h=frac(sin(float3(dot(at,float2(127.1,311.7)),dot(at,float2(269.5,183.3)),dot(at,float2(41.3,289.1))))*43758.5453);
    float wide=h.z<0.35?0.001:lerp(0.12,0.42,h.z);
    tuft=max(tuft,1-smoothstep(0.35,1.0,distance(at+h.xy,tq)/wide));
  }
  float stands=max(step(frac(Seed.g*19.3+Random*5.1),tuft),step(0.975,frac(Seed.g*23.9+Random*3.7)));
  stature*=lerp(1,0.9+0.9*tuft,wooded); fade*=lerp(1,stands,wooded);
}
)");
			}
			Offset->Code = TEXT("float reach=distance(Root,Eye); float fade = ") + Fade + TEXT("; float spread = ") + StatureSpread + TEXT(R"(;
float2 p = Root.xy;
float relief = 0.65*sin(p.x*0.027+p.y*0.013)*sin(p.y*0.039-p.x*0.011);
// Wind over short grass: the air leans a patch over a little and lets go, no two patches together, while every
// blade trembles at its own rate from its own start. Nothing travels across the lawn as a wave.
float2 sway=0;
[branch] if(reach < 3500 && WindSpeed > 0.05) {
  float own=frac(Seed.g*13.7+Random*3.3), other=frac(Seed.g*29.1+Random*7.7);
  float2 patch=p/520.0; float2 pi=floor(patch), pf=frac(patch); pf=pf*pf*(3-2*pf);
  #define GH(q) (0.5+0.5*sin(Time*(0.35+0.5*frac(sin(dot(q,float2(41.3,289.1)))*43758.5453))+6.2831853*frac(sin(dot(q,float2(269.5,183.3)))*43758.5453)))
  float gust=lerp(lerp(GH(pi),GH(pi+float2(1,0)),pf.x),lerp(GH(pi+float2(0,1)),GH(pi+float2(1,1)),pf.x),pf.y);
  #undef GH
  float force=saturate(WindSpeed/12.0);
  float tremble=sin(Time*(3.0+5.0*own)+6.2831853*other)*(0.35+0.65*gust);
  float2 downwind=float2(WindDirX,WindDirY);
  sway=(downwind*(1.5*gust*(0.6+0.8*own)+0.5*tremble)+float2(-downwind.y,downwind.x)*0.35*sin(Time*(2.1+3.7*other)+6.2831853*own))
    *force*1.6*(1-smoothstep(1800,3500,reach));
}
float tip = Along.r*Along.r;
float bendAngle=6.2831853*frac(Seed.g*7.13+Random);
float2 lean=lerp(0.25,3.0,frac(Seed.g*17.31+Random*0.61803399))*float2(cos(bendAngle),sin(bendAngle));
// Grass grows in clumps, not blade by blade: each has its own height and its own way of leaning, and spreads a little
// from its middle. Clumps are of every shape, a hand to a stride wide.
float clumpHeight=1; float2 clumpLean=0;
[branch] if(reach < 4500) {
  float2 cp=p/34.0+0.35*float2(sin(p.y/61.0),sin(p.x/53.0)), cc=floor(cp); float best=9; float2 mid=0, id=0;
  for(int cy=-1;cy<=1;cy++) for(int cx=-1;cx<=1;cx++) {
    float2 at=cc+float2(cx,cy);
    float2 h=frac(sin(float2(dot(at,float2(127.1,311.7)),dot(at,float2(269.5,183.3))))*43758.5453);
    float dd=dot(at+h-cp,at+h-cp);
    if(dd<best){best=dd;mid=cp-at-h;id=h;}
  }
  clumpHeight=lerp(0.62,1.42,id.x*id.x*0.6+id.y*0.4);
  float turn=6.2831853*frac(id.x*5.3+id.y*3.1);
  clumpLean=(float2(cos(turn),sin(turn))*1.5+mid*1.6)*(0.4+id.y);
}
lean+=clumpLean;
float stature=clamp(Growth.b*2*spread*clumpHeight,0.40,2.0);
)") + (Variety.Name == FName(TEXT("branch")) ? TEXT("stature=1;\n") : OnWoodFloor(Variety.Name) ? TEXT("stature=spread;\n") : TEXT("")) + WornShape + TEXT(R"(
return ((float3((sway+lean)*tip*)") + (Variety.Name == FName(TEXT("litter")) || Variety.Name == FName(TEXT("branch")) || Variety.Name == FName(TEXT("fallen")) ? TEXT("0.0") : TEXT("1.0")) + TEXT(R"(,0) + float3(0,0,(Here.z-BladeRoot.z)*(stature-1)+relief))*fade + (Root-Here)*(1-fade))
;)");
			UMaterialExpression* FinalOffset = Offset;
			// Leaves blow onto a path; nothing that grows stands on one.
			const bool bNearTuft = Variety.Name == FName(TEXT("near"));
			if ((bNearTuft && FallbackWeights) || (StreetscapeMask && Variety.Name != FName(TEXT("litter"))))
			{
				UMaterialExpressionCustom* ClipRoot = Node<UMaterialExpressionCustom>(Material, 100, 1600);
				ClipRoot->OutputType = CMOT_Float3;
				ClipRoot->Inputs.Empty();
				for (const auto& Pair : {TPair<const TCHAR*, UMaterialExpression*>(TEXT("Root"), Root),
					TPair<const TCHAR*, UMaterialExpression*>(TEXT("Here"), Here),
					TPair<const TCHAR*, UMaterialExpression*>(TEXT("Offset"), Offset)})
				{
					FCustomInput& In = ClipRoot->Inputs.AddDefaulted_GetRef();
					In.InputName = Pair.Key;
					In.Input.Connect(0, Pair.Value);
				}
				FString Allowed = TEXT("true");
				if (FallbackWeights && bNearTuft)
				{
					FCustomInput& Weights = ClipRoot->Inputs.AddDefaulted_GetRef();
					Weights.InputName = TEXT("Weights");
					Weights.Input.Connect(0, NearSurfaceWeights(Material, RootCoords, RootBoundary, FallbackWeights, Manifest));
					Allowed = TEXT("Weights.r>0.5");
				}
				if (StreetscapeMask)
				{
					auto* Mask = Node<UMaterialExpressionTextureSample>(Material, -900, 1800);
					Mask->Texture = StreetscapeMask;
					Mask->SamplerType = SAMPLERTYPE_LinearGrayscale;
					Mask->Coordinates.Connect(0, RootCoords);
					Mask->MipValueMode = TMVM_MipLevel;
					Mask->ConstMipValue = 0;
					FCustomInput& Street = ClipRoot->Inputs.AddDefaulted_GetRef();
					Street.InputName = TEXT("Street");
					Street.Input.Connect(1, Mask);
					Allowed += TEXT(" && Street>0.5");
				}
				ClipRoot->Code = TEXT("return ") + Allowed + TEXT(" ? Offset : Root-Here-float3(0,0,5);");
				FinalOffset = ClipRoot;
			}
			UMaterialEditingLibrary::ConnectMaterialProperty(FinalOffset, TEXT(""), MP_WorldPositionOffset);
		}

		UMaterialEditingLibrary::RecompileMaterial(Material);
		return Material;
	}

	/**
	 * The ground: per class a scanned material, blended where classes meet. Evidence sets the colour that varies
	 * over tens of metres (the macro colour map times the fitted albedo scale) and, when the build has one, what the
	 * photo shows finer than that (the ratio map: rows, tracks, markings, patches). The scan adds everything finer
	 * still: its colour divided by its own mean, so it never shifts the colour. Close scan maps use the same
	 * physical coordinates; distant colour mixes scales or offsets to hide repeats. The class weights are cut to a sharp
	 * edge where they cross one half, so an edge is as crisp as the photo's rather than as wide as a weightmap texel.
	 */
	UMaterial* MakeGroundMaterial(UTexture2D* Macro, UTexture2D* Ratio, UTexture2D* Survey, UTexture2D* OrthoMasks, UTexture2D* OrthoColour, UTexture2D* FallbackWeights, UTexture2D* Grain, const FLawnTextures& Lawn, UTexture2D* RootBoundary, UTexture2D* RootFallback, UTexture2D* StreetscapeMask, UTexture2D* ProcfillGrowth, UTexture2D* ProcfillDebug, const FManifest& Manifest, UTexture2D* Detail, UTexture2D* Growth, int32 Quads, double QuadCm, float AlbedoScale,
		const TArray<FLayer>& Layers, const TArray<ULandscapeGrassType*>& GrassTypes, TArray<UPackage*>& Packages)
	{
		UMaterial* Material = NewAsset<UMaterial>(TEXT("M_Ground"), Packages);
		// Aerial pictures decide where each surface lies and are never drawn, near or far: what shows is the
		// surfaces' own materials. The survey's colour, detail and grain are pictures too.
		Ratio = nullptr;
		Survey = nullptr;
		OrthoColour = nullptr;
		Grain = nullptr;
		UMaterialExpressionWorldPosition* GroundPosition = Node<UMaterialExpressionWorldPosition>(Material, -1500, 300);
		GroundPosition->WorldPositionShaderOffset = WPT_ExcludeAllShaderOffsets;
		UMaterialExpressionCameraPositionWS* GroundEye = Node<UMaterialExpressionCameraPositionWS>(Material, -1500, 400);
		UMaterialExpression* LawnBlend = LawnFarBlend(Material, GroundPosition, GroundEye, Node<UMaterialExpressionVertexNormalWS>(Material, -1500, 500), Manifest.Turf);
		UMaterialExpressionCustom* PhotoShare = Node<UMaterialExpressionCustom>(Material, -1300, 200);
		PhotoShare->OutputType = CMOT_Float1;
		PhotoShare->Inputs.Empty();
		FCustomInput& PhotoPosition = PhotoShare->Inputs.AddDefaulted_GetRef();
		PhotoPosition.InputName = TEXT("Here");
		PhotoPosition.Input.Connect(0, GroundPosition);
		FCustomInput& PhotoCamera = PhotoShare->Inputs.AddDefaulted_GetRef();
		PhotoCamera.InputName = TEXT("Eye");
		PhotoCamera.Input.Connect(0, GroundEye);
		PhotoShare->Code = TEXT("return 0;");
		UMaterialExpressionMultiply* MacroAlbedo = Node<UMaterialExpressionMultiply>(Material, -700, 0);
		MacroAlbedo->A.Connect(0, Sample(Material, Macro, Quads, SAMPLERTYPE_Color, 0));
		MacroAlbedo->ConstB = AlbedoScale;
		UMaterialExpressionLandscapeLayerCoords* TileCoords = Node<UMaterialExpressionLandscapeLayerCoords>(Material, -1000, -750);
		TileCoords->MappingScale = float(Quads);
		UMaterialExpression* Base = MacroAlbedo;
		// 1 inside the survey's footprint box, 0 outside: the survey's ratio replaces the imagery's there, and the grain,
		// which is the survey's own fine texture at another place, is not laid over it.
		UMaterialExpression* InSurvey = nullptr;
		if (Ratio)
		{
			// Encoded 8-bit value v in 0..1 is a power of two: 2 ^ (range * (255 v - zero) / zero).
			UMaterialExpressionMultiply* Scaled = Node<UMaterialExpressionMultiply>(Material, -1000, -300);
			Scaled->A.Connect(0, Sample(Material, Ratio, Quads, SAMPLERTYPE_LinearColor, -300));
			Scaled->ConstB = float(Manifest.RatioLog2Range * 255.0 / Manifest.RatioZero);
			UMaterialExpressionAdd* Exponent = Node<UMaterialExpressionAdd>(Material, -900, -300);
			Exponent->A.Connect(0, Scaled);
			Exponent->ConstB = float(-Manifest.RatioLog2Range);
			UMaterialExpressionConstant* Two = Node<UMaterialExpressionConstant>(Material, -900, -400);
			Two->R = 2.f;
			UMaterialExpressionPower* Fine = Node<UMaterialExpressionPower>(Material, -800, -300);
			Fine->Base.Connect(0, Two);
			Fine->Exponent.Connect(0, Exponent);
			UMaterialExpression* FineUsed = Fine;
			if (Survey)
			{
				// The file's place in the tile: u runs north and v east, as the landscape's own coordinates do.
				UMaterialExpressionLandscapeLayerCoords* TileUv = Node<UMaterialExpressionLandscapeLayerCoords>(Material, -1300, -1200);
				TileUv->MappingScale = float(Quads);
				const auto Axis = [&](bool bNorth, int32 Y)
				{
					UMaterialExpressionComponentMask* One = Node<UMaterialExpressionComponentMask>(Material, -1200, Y);
					One->Input.Connect(0, TileUv);
					One->R = bNorth;
					One->G = !bNorth;
					One->B = false;
					One->A = false;
					const double TileM = Manifest.TileSizeCm / 100;
					const double Extent = bNorth ? Manifest.SurveyNorthM : Manifest.SurveyEastM;
					const double Start = bNorth ? Manifest.SurveySouthM : Manifest.SurveyWestM;
					UMaterialExpressionMultiply* Metres = Node<UMaterialExpressionMultiply>(Material, -1100, Y);
					Metres->A.Connect(0, One);
					Metres->ConstB = float(TileM / Extent);
					UMaterialExpressionAdd* Local = Node<UMaterialExpressionAdd>(Material, -1000, Y);
					Local->A.Connect(0, Metres);
					Local->ConstB = float(-Start / Extent);
					return Local;
				};
				UMaterialExpressionAdd* SurveyU = Axis(true, -1200);
				UMaterialExpressionAdd* SurveyV = Axis(false, -1300);
				UMaterialExpressionAppendVector* SurveyUv = Node<UMaterialExpressionAppendVector>(Material, -900, -1250);
				SurveyUv->A.Connect(0, SurveyU);
				SurveyUv->B.Connect(0, SurveyV);
				UMaterialExpressionTextureSample* SurveySample = Node<UMaterialExpressionTextureSample>(Material, -800, -1250);
				SurveySample->Texture = Survey;
				SurveySample->AutoSetSampleType();
				UMaterialExpression* SurveyCoords = PaddedUv(Material, SurveyUv, Survey, -1250);
				SurveySample->Coordinates.Connect(0, SurveyCoords);
				UMaterialExpressionCustom* FineGradients = Node<UMaterialExpressionCustom>(Material, -1100, -1650);
				FineGradients->OutputType = CMOT_Float4;
				FineGradients->Inputs.Empty();
				FCustomInput& Here = FineGradients->Inputs.AddDefaulted_GetRef();
				Here.InputName = TEXT("Here");
				Here.Input.Connect(0, GroundPosition);
				FCustomInput& Eye = FineGradients->Inputs.AddDefaulted_GetRef();
				Eye.InputName = TEXT("Eye");
				Eye.Input.Connect(0, GroundEye);
				FCustomInput& PhotoUv = FineGradients->Inputs.AddDefaulted_GetRef();
				PhotoUv.InputName = TEXT("UV");
				PhotoUv.Input.Connect(0, SurveyCoords);
				const double NorthUvM = Manifest.SurveyNorthM * FMath::RoundUpToPowerOfTwo(uint32(Survey->Source.GetSizeX())) / Survey->Source.GetSizeX();
				const double EastUvM = Manifest.SurveyEastM * FMath::RoundUpToPowerOfTwo(uint32(Survey->Source.GetSizeY())) / Survey->Source.GetSizeY();
				// Keep both footprint directions so the virtual texture can filter anisotropically at grazing angles.
				FineGradients->Code = FString::Printf(TEXT(R"(
float2 dx=ddx(UV), dy=ddy(UV), metres=float2(%.9f,%.9f);
float minimum=0.1*(1-smoothstep(300,1500,distance(Here,Eye)));
dx*=max(1,minimum/max(length(dx*metres),1e-8));
dy*=max(1,minimum/max(length(dy*metres),1e-8));
return float4(dx,dy);
)"), NorthUvM, EastUvM);
				UMaterialExpressionComponentMask* GradientX = Node<UMaterialExpressionComponentMask>(Material, -900, -1650);
				GradientX->Input.Connect(0, FineGradients);
				GradientX->R = true;
				GradientX->G = true;
				GradientX->B = false;
				GradientX->A = false;
				UMaterialExpressionComponentMask* GradientY = Node<UMaterialExpressionComponentMask>(Material, -900, -1750);
				GradientY->Input.Connect(0, FineGradients);
				GradientY->R = false;
				GradientY->G = false;
				GradientY->B = true;
				GradientY->A = true;
				SurveySample->MipValueMode = TMVM_Derivative;
				SurveySample->AutomaticViewMipBias = false;
				SurveySample->CoordinatesDX.Connect(0, GradientX);
				SurveySample->CoordinatesDY.Connect(0, GradientY);
				UMaterialExpressionMultiply* SurveyScaled = Node<UMaterialExpressionMultiply>(Material, -700, -1250);
				SurveyScaled->A.Connect(1, SurveySample);
				SurveyScaled->ConstB = float(Manifest.SurveyLog2Range * 255.0 / Manifest.SurveyZero);
				UMaterialExpressionAdd* SurveyExponent = Node<UMaterialExpressionAdd>(Material, -600, -1250);
				SurveyExponent->A.Connect(0, SurveyScaled);
				SurveyExponent->ConstB = float(-Manifest.SurveyLog2Range);
				UMaterialExpressionPower* SurveyFine = Node<UMaterialExpressionPower>(Material, -500, -1250);
				SurveyFine->Base.Connect(0, Two);
				UMaterialExpression* SurveyLog = SurveyExponent;
				if (Manifest.bSurveyWeighted)
				{
					UMaterialExpressionCustom* Restored = Node<UMaterialExpressionCustom>(Material, -550, -1850);
					Restored->OutputType = CMOT_Float1;
					Restored->Inputs.Empty();
					FCustomInput& Value = Restored->Inputs.AddDefaulted_GetRef();
					Value.InputName = TEXT("Value");
					Value.Input.Connect(0, SurveyExponent);
					FCustomInput& Weight = Restored->Inputs.AddDefaulted_GetRef();
					Weight.InputName = TEXT("Weight");
					Weight.Input.Connect(4, SurveySample);
					// Both channels share a texture footprint; rejected samples contribute neutral weighted log contrast.
					Restored->Code = FString::Printf(TEXT("return clamp(Value / max(Weight,1.0/255.0), -%.6f, %.6f);"),
						Manifest.SurveyLog2Range, Manifest.SurveyLog2Range);
					SurveyLog = Restored;
				}
				SurveyFine->Exponent.Connect(0, SurveyLog);
				// Inside when neither coordinate has left 0 to 1: the floor of each is zero.
				UMaterialExpressionFloor* FloorU = Node<UMaterialExpressionFloor>(Material, -800, -1400);
				FloorU->Input.Connect(0, SurveyU);
				UMaterialExpressionFloor* FloorV = Node<UMaterialExpressionFloor>(Material, -800, -1500);
				FloorV->Input.Connect(0, SurveyV);
				UMaterialExpressionAbs* AbsU = Node<UMaterialExpressionAbs>(Material, -700, -1400);
				AbsU->Input.Connect(0, FloorU);
				UMaterialExpressionAbs* AbsV = Node<UMaterialExpressionAbs>(Material, -700, -1500);
				AbsV->Input.Connect(0, FloorV);
				UMaterialExpressionAdd* Outside = Node<UMaterialExpressionAdd>(Material, -600, -1450);
				Outside->A.Connect(0, AbsU);
				Outside->B.Connect(0, AbsV);
				UMaterialExpressionOneMinus* Inner = Node<UMaterialExpressionOneMinus>(Material, -500, -1450);
				Inner->Input.Connect(0, Outside);
				UMaterialExpressionSaturate* Inside = Node<UMaterialExpressionSaturate>(Material, -400, -1450);
				Inside->Input.Connect(0, Inner);
				// Weighted files carry usable detail in alpha; legacy single-channel files reserve zero for missing pixels.
				UMaterialExpressionMultiply* Has = Node<UMaterialExpressionMultiply>(Material, -650, -1350);
				Has->A.Connect(Manifest.bSurveyWeighted ? 4 : 1, SurveySample);
				Has->ConstB = Manifest.bSurveyWeighted ? 1.f : 255.f;
				UMaterialExpressionSaturate* HasPixel = Node<UMaterialExpressionSaturate>(Material, -550, -1350);
				HasPixel->Input.Connect(0, Has);
				UMaterialExpressionMultiply* Covered = Node<UMaterialExpressionMultiply>(Material, -300, -1450);
				Covered->A.Connect(0, Inside);
				Covered->B.Connect(0, HasPixel);
				UMaterialExpression* Influence = Covered;
				if (OrthoColour)
				{
					UMaterialExpressionTextureSample* Edge = Node<UMaterialExpressionTextureSample>(Material, -650, -1550);
					Edge->Texture = OrthoColour;
					Edge->SamplerType = SAMPLERTYPE_Color;
					Edge->Coordinates.Connect(0, SurveyUv);
					UMaterialExpressionMultiply* Faded = Node<UMaterialExpressionMultiply>(Material, -300, -1550);
					Faded->A.Connect(0, Covered);
					Faded->B.Connect(4, Edge);
					Influence = Faded;
				}
				InSurvey = Influence;
				UMaterialExpressionLinearInterpolate* Replaced = Node<UMaterialExpressionLinearInterpolate>(Material, -450, -1250);
				Replaced->A.Connect(0, Fine);
				Replaced->B.Connect(0, SurveyFine);
				Replaced->Alpha.Connect(0, Influence);
				FineUsed = Replaced;
			}
			UMaterialExpressionLinearInterpolate* CloseFine = Node<UMaterialExpressionLinearInterpolate>(Material, -600, -100);
			CloseFine->ConstA = 1.f;
			CloseFine->B.Connect(0, FineUsed);
			CloseFine->Alpha.Connect(0, PhotoShare);
			UMaterialExpressionMultiply* WithFine = Node<UMaterialExpressionMultiply>(Material, -600, 0);
			WithFine->A.Connect(0, MacroAlbedo);
			WithFine->B.Connect(0, CloseFine);
			Base = WithFine;
		}
		// Grass grain: two reads of the measured texture at different scales and turns, added in log space, so the
		// pattern does not repeat and the strength stays what was measured. 2 ^ (sum / root two) multiplies the base.
		UMaterialExpression* GrassBase = nullptr;
		if (Grain)
		{
			const auto LogRatio = [&](float QuadsPerRepeat, float Turn, int32 Y)
			{
				UMaterialExpressionMultiply* Scaled = Node<UMaterialExpressionMultiply>(Material, -1000, Y);
				Scaled->A.Connect(1, Sample(Material, Grain, QuadsPerRepeat, SAMPLERTYPE_LinearGrayscale, Y, Turn));
				Scaled->ConstB = float(Manifest.GrainLog2Range * 255.0 / Manifest.GrainZero);
				UMaterialExpressionAdd* Centred = Node<UMaterialExpressionAdd>(Material, -900, Y);
				Centred->A.Connect(0, Scaled);
				Centred->ConstB = float(-Manifest.GrainLog2Range);
				return Centred;
			};
			const float Repeat = float(Manifest.GrainRepeatCm / QuadCm);
			UMaterialExpressionAdd* Both = Node<UMaterialExpressionAdd>(Material, -850, -500);
			Both->A.Connect(0, LogRatio(Repeat, 0.f, -500));
			Both->B.Connect(0, LogRatio(Repeat * 0.61f, 37.f, -700));
			UMaterialExpressionMultiply* Joined = Node<UMaterialExpressionMultiply>(Material, -800, -500);
			Joined->A.Connect(0, Both);
			Joined->ConstB = 0.70710678f;
			// Nearer than one texel a pixel the texture is magnified and the grain a soft blotch: it fades down to a share.
			UMaterialExpressionWorldPosition* GrainPlace = Node<UMaterialExpressionWorldPosition>(Material, -1200, -900);
			UMaterialExpressionCameraPositionWS* GrainEye = Node<UMaterialExpressionCameraPositionWS>(Material, -1200, -800);
			UMaterialExpressionDistance* Away = Node<UMaterialExpressionDistance>(Material, -1050, -850);
			Away->A.Connect(0, GrainPlace);
			Away->B.Connect(0, GrainEye);
			UMaterialExpressionMultiply* Texels = Node<UMaterialExpressionMultiply>(Material, -950, -850);
			Texels->A.Connect(0, Away);
			Texels->ConstB = float(1.0 / Manifest.GrainSharpCm);
			UMaterialExpressionSaturate* Sharp = Node<UMaterialExpressionSaturate>(Material, -900, -850);
			Sharp->Input.Connect(0, Texels);
			UMaterialExpressionLinearInterpolate* Fade = Node<UMaterialExpressionLinearInterpolate>(Material, -850, -850);
			Fade->ConstA = float(Manifest.GrainNearShare);
			Fade->ConstB = 1.f;
			Fade->Alpha.Connect(0, Sharp);
			UMaterialExpressionMultiply* Faded = Node<UMaterialExpressionMultiply>(Material, -800, -550);
			Faded->A.Connect(0, Joined);
			Faded->B.Connect(0, Fade);
			UMaterialExpressionMultiply* CloseGrain = Node<UMaterialExpressionMultiply>(Material, -790, -650);
			CloseGrain->A.Connect(0, Faded);
			CloseGrain->B.Connect(0, PhotoShare);
			UMaterialExpression* GrainStrength = CloseGrain;
			if (InSurvey)
			{
				UMaterialExpressionOneMinus* Outside = Node<UMaterialExpressionOneMinus>(Material, -900, -600);
				Outside->Input.Connect(0, InSurvey);
				UMaterialExpressionMultiply* Kept = Node<UMaterialExpressionMultiply>(Material, -780, -600);
				Kept->A.Connect(0, CloseGrain);
				Kept->B.Connect(0, Outside);
				GrainStrength = Kept;
			}
			// Three channels: a power takes the width of its base, and the exponent differs by band.
			UMaterialExpressionConstant3Vector* GrainTwo = Node<UMaterialExpressionConstant3Vector>(Material, -800, -600);
			GrainTwo->Constant = FLinearColor(2, 2, 2);
			// The grain is a colour: each band goes with the luminance by its own measured slope.
			UMaterialExpressionConstant3Vector* GrainTint = Node<UMaterialExpressionConstant3Vector>(Material, -800, -450);
			GrainTint->Constant = Manifest.GrainTint;
			UMaterialExpressionMultiply* GrainByBand = Node<UMaterialExpressionMultiply>(Material, -780, -500);
			GrainByBand->A.Connect(0, GrainStrength);
			GrainByBand->B.Connect(0, GrainTint);
			UMaterialExpressionPower* GrainPower = Node<UMaterialExpressionPower>(Material, -750, -500);
			GrainPower->Base.Connect(0, GrainTwo);
			GrainPower->Exponent.Connect(0, GrainByBand);
			UMaterialExpressionMultiply* WithGrain = Node<UMaterialExpressionMultiply>(Material, -650, -500);
			WithGrain->A.Connect(0, Base);
			WithGrain->B.Connect(0, GrainPower);
			GrassBase = WithGrain;
		}
		if (ProcfillGrowth)
		{
			UMaterialExpressionMultiply* Encoded = Node<UMaterialExpressionMultiply>(Material, -600, -1500);
			Encoded->A.Connect(4, Sample(Material, ProcfillGrowth, Quads, SAMPLERTYPE_LinearColor, -1500));
			Encoded->ConstB = 255.f / 127.f;
			UMaterialExpressionAdd* Exponent = Node<UMaterialExpressionAdd>(Material, -500, -1500);
			Exponent->A.Connect(0, Encoded);
			Exponent->ConstB = -1.f;
			UMaterialExpressionConstant* Two = Node<UMaterialExpressionConstant>(Material, -500, -1700);
			Two->R = 2.f;
			UMaterialExpressionPower* Ratio = Node<UMaterialExpressionPower>(Material, -400, -1500);
			Ratio->Base.Connect(0, Two);
			Ratio->Exponent.Connect(0, Exponent);
			const auto Overlay = [&](UMaterialExpression* Input)
			{
				UMaterialExpressionMultiply* Result = Node<UMaterialExpressionMultiply>(Material, -300, -1500);
				Result->A.Connect(0, Input);
				Result->B.Connect(0, Ratio);
				return Result;
			};
			Base = Overlay(Base);
			if (GrassBase) GrassBase = Overlay(GrassBase);
		}
		UMaterialExpressionTextureSample* MixNoise = Sample(Material, Detail, 1100.0 / QuadCm, SAMPLERTYPE_LinearGrayscale, 250);
		UMaterialExpressionCustom* ScanMix = Node<UMaterialExpressionCustom>(Material, -900, 350);
		ScanMix->OutputType = CMOT_Float1;
		ScanMix->Inputs.Empty();
		FCustomInput& MixPattern = ScanMix->Inputs.AddDefaulted_GetRef();
		MixPattern.InputName = TEXT("Pattern");
		MixPattern.Input.Connect(1, MixNoise);
		FCustomInput& MixPosition = ScanMix->Inputs.AddDefaulted_GetRef();
		MixPosition.InputName = TEXT("Here");
		MixPosition.Input.Connect(0, GroundPosition);
		FCustomInput& MixCamera = ScanMix->Inputs.AddDefaulted_GetRef();
		MixCamera.InputName = TEXT("Eye");
		MixCamera.Input.Connect(0, GroundEye);
		ScanMix->Code = TEXT("return Pattern*smoothstep(1500,3000,distance(Here,Eye));");
		const auto Mix = [&](UMaterialExpression* A, UMaterialExpression* B, int32 X, int32 Y)
		{
			UMaterialExpressionLinearInterpolate* Out = Node<UMaterialExpressionLinearInterpolate>(Material, X, Y);
			Out->A.Connect(0, A);
			Out->B.Connect(0, B);
			Out->Alpha.Connect(0, ScanMix);
			return Out;
		};
		const auto Combine = [&](UMaterialExpression* Sum, UMaterialExpression* Term, int32 X, int32 Y) -> UMaterialExpression*
		{
			if (!Sum)
			{
				return Term;
			}
			UMaterialExpressionAdd* Out = Node<UMaterialExpressionAdd>(Material, X, Y);
			Out->A.Connect(0, Sum);
			Out->B.Connect(0, Term);
			return Out;
		};
		UMaterialExpression* ColourSum = nullptr;
		UMaterialExpression* NormalSum = nullptr;
		UMaterialExpression* RoughSum = nullptr;
		UMaterialExpression* WeightSum = nullptr;
		UMaterialExpression* GrassSharp = nullptr;
		UMaterialExpression* GrassPlacement = nullptr;
		UMaterialExpression* GrassWeight = nullptr;
		UMaterialExpression* NativeMasks = nullptr;
		UMaterialExpression* NativeCoverage = nullptr;
		UMaterialExpression* NativeInfluence = nullptr;
		UMaterialExpressionTextureSample* NativeColour = nullptr;
		UMaterialExpressionTextureSample* OriginalWeights = FallbackWeights
			? Sample(Material, FallbackWeights, Quads, SAMPLERTYPE_LinearColor, 650) : nullptr;
		if (OrthoMasks)
		{
			UMaterialExpressionLandscapeLayerCoords* TileUv = Node<UMaterialExpressionLandscapeLayerCoords>(Material, -1500, 700);
			TileUv->MappingScale = float(Quads);
			UMaterialExpressionCustom* Uv = Node<UMaterialExpressionCustom>(Material, -1300, 700);
			Uv->OutputType = CMOT_Float2;
			Uv->Inputs.Empty();
			FCustomInput& Input = Uv->Inputs.AddDefaulted_GetRef();
			Input.InputName = TEXT("UV");
			Input.Input.Connect(0, TileUv);
			Uv->Code = FString::Printf(TEXT("return (UV*%.6f-float2(%.6f,%.6f))/float2(%.6f,%.6f);"),
				Manifest.TileSizeCm / 100, Manifest.OrthoSouthM, Manifest.OrthoWestM, Manifest.OrthoNorthM, Manifest.OrthoEastM);
			UMaterialExpressionTextureSample* Masks = Node<UMaterialExpressionTextureSample>(Material, -1100, 700);
			Masks->Texture = OrthoMasks;
			Masks->AutoSetSampleType();
			Masks->Coordinates.Connect(0, PaddedUv(Material, Uv, OrthoMasks, 700));
			NativeMasks = Masks;
			if (OrthoColour)
			{
				NativeColour = Node<UMaterialExpressionTextureSample>(Material, -1100, 800);
				NativeColour->Texture = OrthoColour;
				NativeColour->SamplerType = SAMPLERTYPE_Color;
				NativeColour->Coordinates.Connect(0, Uv);
			}
			UMaterialExpressionCustom* Coverage = Node<UMaterialExpressionCustom>(Material, -900, 700);
			Coverage->OutputType = CMOT_Float1;
			Coverage->Inputs.Empty();
			FCustomInput& At = Coverage->Inputs.AddDefaulted_GetRef();
			At.InputName = TEXT("UV");
			At.Input.Connect(0, Uv);
			FCustomInput& Shares = Coverage->Inputs.AddDefaulted_GetRef();
			Shares.InputName = TEXT("Masks");
			Shares.Input.Connect(0, Masks);
			Coverage->Code = TEXT("return all(UV>=0)&&all(UV<=1) ? saturate(dot(Masks.rgb,float3(1,1,1))) : 0;");
			NativeCoverage = Coverage;
			NativeInfluence = Coverage;
			if (NativeColour)
			{
				UMaterialExpressionMin* Faded = Node<UMaterialExpressionMin>(Material, -700, 800);
				Faded->A.Connect(0, Coverage);
				Faded->B.Connect(4, NativeColour);
				NativeInfluence = Faded;
			}
		}
		UMaterialExpression* NearWeights = RootFallback ? NearSurfaceWeights(Material, TileCoords, RootBoundary, RootFallback, Manifest) : nullptr;
		UMaterialExpressionCustom* DetailShare = Node<UMaterialExpressionCustom>(Material, -1200, 350);
		DetailShare->OutputType = CMOT_Float1;
		DetailShare->Inputs.Empty();
		FCustomInput& PositionInput = DetailShare->Inputs.AddDefaulted_GetRef();
		PositionInput.InputName = TEXT("Here");
		PositionInput.Input.Connect(0, GroundPosition);
		FCustomInput& EyeInput = DetailShare->Inputs.AddDefaulted_GetRef();
		EyeInput.InputName = TEXT("Eye");
		EyeInput.Input.Connect(0, GroundEye);
		DetailShare->Code = TEXT("return lerp(1.0,0.8,smoothstep(1500.0,10000.0,distance(Here,Eye)));");
		int32 Row = 0;
		for (const FLayer& Layer : Layers)
		{
			const float Repeat = float(Layer.Scan.SizeCm / QuadCm);
			const int32 Y = 1000 + Row * 1500;
			UMaterialExpression* ScanColour = nullptr;
			if (Layer.Name == GrassLayer)
			{
				UMaterialExpressionTextureSample* Near = Sample(Material, Layer.Colour, Repeat, SAMPLERTYPE_Color, Y);
				UMaterialExpressionTextureSample* Far = Sample(Material, Layer.Colour, Repeat * 2.3f, SAMPLERTYPE_Color, Y + 250, 31.f);
				ScanColour = Mix(Near, Far, -400, Y);
			}
			else
			{
				ScanColour = BombColour(Material, Layer.Colour, Repeat, GroundPosition, GroundEye, Y);
			}
			UMaterialExpressionConstant3Vector* Mean = Node<UMaterialExpressionConstant3Vector>(Material, -500, Y);
			Mean->Constant = Layer.Scan.MeanColour;
			UMaterialExpressionDivide* Structure = Node<UMaterialExpressionDivide>(Material, -300, Y);
			Structure->A.Connect(0, ScanColour);
			Structure->B.Connect(0, Mean);
			UMaterialExpressionCustom* TextureContrast = Node<UMaterialExpressionCustom>(Material, -300, Y + 75);
			TextureContrast->OutputType = CMOT_Float3;
			TextureContrast->Inputs.Empty();
			FCustomInput& ScanPattern = TextureContrast->Inputs.AddDefaulted_GetRef();
			ScanPattern.InputName = TEXT("Pattern");
			ScanPattern.Input.Connect(0, Structure);
			// The stones in worn asphalt stand out pale and dark from the tar; the scan is of a newer, more even road.
			TextureContrast->Code = Layer.Name == PavedLayer ? TEXT("float grain=dot(Pattern,float3(0.2126,0.7152,0.0722)); return clamp(1+(grain-1)*2.6,0.25,2.6)*lerp(float3(1,1,1),Pattern/max(grain,0.01),0.6);") : TEXT("return clamp(1+(Pattern-1)*1.6,0.2,2.0);");
			UMaterialExpressionLinearInterpolate* DetailAmount = Node<UMaterialExpressionLinearInterpolate>(Material, -250, Y + 50);
			DetailAmount->ConstA = 1.f;
			DetailAmount->B.Connect(0, TextureContrast);
			DetailAmount->Alpha.Connect(0, DetailShare);
			UMaterialExpressionMultiply* Albedo = Node<UMaterialExpressionMultiply>(Material, -200, Y);
			UMaterialExpression* LayerBase = Layer.Name == GrassLayer && GrassBase ? GrassBase : Base;
			if (!Survey && !OrthoColour)
			{
				// At close range the class supplies the finish; only a light tint comes from the aerial image.
				auto* ClassAlbedo = Node<UMaterialExpressionConstant3Vector>(Material, -600, Y - 200);
				ClassAlbedo->Constant = Layer.MeanColour;
				auto* Tinted = Node<UMaterialExpressionLinearInterpolate>(Material, -400, Y - 200);
				Tinted->A.Connect(0, ClassAlbedo);
				Tinted->B.Connect(0, LayerBase);
				Tinted->Alpha.Connect(0, PhotoShare);
				LayerBase = Tinted;
			}
			if (NativeColour && Layer.OrthoMean)
			{
				UMaterialExpressionConstant3Vector* PhotoMean = Node<UMaterialExpressionConstant3Vector>(Material, -600, Y - 300);
				PhotoMean->Constant = *Layer.OrthoMean;
				UMaterialExpressionCustom* Pattern = Node<UMaterialExpressionCustom>(Material, -450, Y - 300);
				Pattern->OutputType = CMOT_Float3;
				Pattern->Inputs.Empty();
				for (const auto& Pair : {TPair<const TCHAR*, UMaterialExpression*>(TEXT("Base"), LayerBase),
					TPair<const TCHAR*, UMaterialExpression*>(TEXT("Photo"), NativeColour),
					TPair<const TCHAR*, UMaterialExpression*>(TEXT("Mean"), PhotoMean)})
				{
					FCustomInput& Input = Pattern->Inputs.AddDefaulted_GetRef();
					Input.InputName = Pair.Key;
					Input.Input.Connect(0, Pair.Value);
				}
				// Recolouring into the measured material space must not turn survey hue into extra brightness detail.
				Pattern->Code = TEXT("float3 luma=float3(0.2126,0.7152,0.0722); float3 tinted=Base*Photo/Mean; float target=saturate(dot(Base,luma)*dot(Photo,luma)/max(dot(Mean,luma),1e-4)); float energy=dot(tinted,luma); float3 colour=target+(tinted-energy)*(target/max(energy,1e-4)); float chroma=saturate((1-target)/max(max(colour.r,max(colour.g,colour.b))-target,1e-4)); return target+(colour-target)*chroma;");
				UMaterialExpressionMin* Covered = Node<UMaterialExpressionMin>(Material, -450, Y - 400);
				Covered->A.Connect(0, NativeCoverage);
				Covered->B.Connect(4, NativeColour);
				UMaterialExpressionLinearInterpolate* Applied = Node<UMaterialExpressionLinearInterpolate>(Material, -300, Y - 300);
				Applied->A.Connect(0, LayerBase);
				Applied->B.Connect(0, Pattern);
				Applied->Alpha.Connect(0, Covered);
				LayerBase = Applied;
			}
			if (Layer.Name == PavedLayer)
			{
				// Asphalt and concrete are close to grey whatever cast the aerial photo has, and no lot is one even
				// tone: it is laid and patched in slabs several metres across, worn pale where wheels run, and
				// stained dark in spots where cars stand.
				UMaterialExpressionCustom* Worn = Node<UMaterialExpressionCustom>(Material, -350, Y - 100);
				Worn->OutputType = CMOT_Float3;
				Worn->Inputs.Empty();
				for (const auto& Pair : {TPair<const TCHAR*, UMaterialExpression*>(TEXT("Base"), LayerBase),
					TPair<const TCHAR*, UMaterialExpression*>(TEXT("Here"), GroundPosition)})
				{
					FCustomInput& Input = Worn->Inputs.AddDefaulted_GetRef();
					Input.InputName = Pair.Key;
					Input.Input.Connect(0, Pair.Value);
				}
				UMaterialExpressionLandscapeLayerSample* PavedShare = Node<UMaterialExpressionLandscapeLayerSample>(Material, -500, Y - 50);
				PavedShare->ParameterName = Layer.Name;
				PavedShare->PreviewWeight = 1;
				FCustomInput& ShareInput = Worn->Inputs.AddDefaulted_GetRef();
				ShareInput.InputName = TEXT("Share");
				ShareInput.Input.Connect(0, PavedShare);
				Worn->Code = FString(EnvGenPavingWear) + EnvGenPavingView + TEXT(R"(
float luma=dot(Base,float3(0.2126,0.7152,0.0722));
// Asphalt is laid at about 0.05 and bleaches to 0.12, 0.15 at the most (measured by the EPA's and FHWA's pavement
// surveys); a photo reads it brighter. Paler paving stays the paler, within that.
float3 grey=lerp(float3(luma,luma,luma),Base,0.25)*float3(1.0,1.0,1.03)*(0.150*(1.0-exp(-luma/0.150))/max(luma,0.001));
[branch] if (Share<0.02) return grey;
return wear.Paving(grey,p,Share,pixel);)");
				LayerBase = Worn;
			}
			else if (Layer.Name == SoilLayer)
			{
				// Bare earth is damp in one place and dusty in the next, over metres and never twice the same.
				UMaterialExpressionCustom* Uneven = Node<UMaterialExpressionCustom>(Material, -350, Y - 100);
				Uneven->OutputType = CMOT_Float3;
				Uneven->Inputs.Empty();
				for (const auto& Pair : {TPair<const TCHAR*, UMaterialExpression*>(TEXT("Base"), LayerBase),
					TPair<const TCHAR*, UMaterialExpression*>(TEXT("Here"), GroundPosition)})
				{
					FCustomInput& Input = Uneven->Inputs.AddDefaulted_GetRef();
					Input.InputName = Pair.Key;
					Input.Input.Connect(0, Pair.Value);
				}
				Uneven->Code = TEXT(R"(#define H(q) frac(sin(dot(q,float2(91.7,247.3)))*43758.5453)
#define VN(p,o) { float2 i=floor(p), f=frac(p); f=f*f*(3-2*f); o=lerp(lerp(H(i),H(i+float2(1,0)),f.x),lerp(H(i+float2(0,1)),H(i+float2(1,1)),f.x),f.y); }
float broad; VN(Here.xy/640.0,broad);
float2 turned=float2(Here.x*0.8-Here.y*0.6,Here.x*0.6+Here.y*0.8);
float mid; VN(turned/170.0,mid);
float fine; VN(turned/43.0+5.0,fine);
float wide; VN(turned/2600.0+11.0,wide);
#undef VN
#undef H
float damp=broad*0.36+wide*0.24+mid*0.25+fine*0.15-0.5;
return Base*(1-0.46*damp)*lerp(float3(1,1,1),float3(1.03,0.99,0.93),saturate(damp*2));)");
				LayerBase = Uneven;
			}
			Albedo->A.Connect(0, LayerBase);
			Albedo->B.Connect(0, DetailAmount);
			UMaterialExpression* SurfaceAlbedo = Albedo;
			const FLayer* Wash = Layer.Name == SoilLayer && Manifest.Washes
				? Manifest.Rubble.FindByPredicate([](const FLayer& Each) { return Each.Name == FName(TEXT("wash")); }) : nullptr;
			UMaterialExpressionCustom* BedShare = nullptr;
			const float WashRepeat = Wash ? float(Wash->Scan.SizeCm / QuadCm) : 1.f;
			if (Wash)
			{
				// Floods leave the bed of a wash loose and pale: sand and small gravel, sorted, ending in a ragged edge.
				BedShare = Node<UMaterialExpressionCustom>(Material, -300, Y - 700);
				BedShare->OutputType = CMOT_Float1;
				BedShare->Inputs.Empty();
				FCustomInput& BedInput = BedShare->Inputs.AddDefaulted_GetRef();
				BedInput.InputName = TEXT("Bed");
				BedInput.Input.Connect(1, Sample(Material, Manifest.Washes, Quads, SAMPLERTYPE_LinearGrayscale, Y - 700));
				FCustomInput& BedHere = BedShare->Inputs.AddDefaulted_GetRef();
				BedHere.InputName = TEXT("Here");
				BedHere.Input.Connect(0, GroundPosition);
				BedShare->Code = TEXT(R"(#define H(q) frac(sin(dot(q,float2(91.7,247.3)))*43758.5453)
#define VN(p,o) { float2 i=floor(p), f=frac(p); f=f*f*(3-2*f); o=lerp(lerp(H(i),H(i+float2(1,0)),f.x),lerp(H(i+float2(0,1)),H(i+float2(1,1)),f.x),f.y); }
float a; VN(Here.xy/120.0,a); float b; VN(Here.xy/27.0+9.0,b);
#undef VN
#undef H
return smoothstep(0.38,0.62,Bed+(a*0.65+b*0.35-0.5)*0.7*smoothstep(0.02,0.3,Bed)*smoothstep(0.98,0.7,Bed));)");
				UMaterialExpressionCustom* Sandy = Node<UMaterialExpressionCustom>(Material, -100, Y - 700);
				Sandy->OutputType = CMOT_Float3;
				Sandy->Inputs.Empty();
				UMaterialExpressionConstant3Vector* SandMean = Node<UMaterialExpressionConstant3Vector>(Material, -300, Y - 750);
				SandMean->Constant = Wash->Scan.MeanColour;
				for (const auto& Pair : {TPair<const TCHAR*, UMaterialExpression*>(TEXT("Ground"), Albedo), TPair<const TCHAR*, UMaterialExpression*>(TEXT("Base"), LayerBase),
					TPair<const TCHAR*, UMaterialExpression*>(TEXT("Bed"), BedShare), TPair<const TCHAR*, UMaterialExpression*>(TEXT("Mean"), SandMean),
					TPair<const TCHAR*, UMaterialExpression*>(TEXT("Sand"), BombColour(Material, Wash->Colour, WashRepeat, GroundPosition, GroundEye, Y - 800))})
				{
					FCustomInput& Input = Sandy->Inputs.AddDefaulted_GetRef();
					Input.InputName = Pair.Key;
					Input.Input.Connect(0, Pair.Value);
				}
				Sandy->Code = TEXT("float luma=dot(Base,float3(0.2126,0.7152,0.0722)); float3 sand=lerp(Base,luma*float3(1.10,1.0,0.84),0.35)*1.24*clamp(1+(Sand/Mean-1)*1.2,0.3,2.0); return lerp(Ground,sand,Bed);");
				SurfaceAlbedo = Sandy;
			}
			UMaterialExpression* BrokenShare = nullptr;
			const float RubbleRepeat = float(Manifest.Rubble[0].Scan.SizeCm / QuadCm);
			const FLayer& Leaves = *Manifest.Rubble.FindByPredicate([](const FLayer& Each) { return Each.Name == FName(TEXT("leaves")); });
			const float LeavesRepeat = float(Leaves.Scan.SizeCm / QuadCm);
			if (Layer.Name == PavedLayer)
			{
				UMaterialExpressionLandscapeLayerSample* PavedShare = Node<UMaterialExpressionLandscapeLayerSample>(Material, -500, Y + 50);
				PavedShare->ParameterName = Layer.Name;
				PavedShare->PreviewWeight = 1;
				const auto Wear = [&](const TCHAR* Code, ECustomMaterialOutputType Type)
				{
					UMaterialExpressionCustom* Out = Node<UMaterialExpressionCustom>(Material, -100, Y + 50);
					Out->OutputType = Type;
					Out->Inputs.Empty();
					for (const auto& Pair : {TPair<const TCHAR*, UMaterialExpression*>(TEXT("Here"), GroundPosition), TPair<const TCHAR*, UMaterialExpression*>(TEXT("Share"), PavedShare)})
					{
						FCustomInput& Input = Out->Inputs.AddDefaulted_GetRef();
						Input.InputName = Pair.Key;
						Input.Input.Connect(0, Pair.Value);
					}
					Out->Code = FString(EnvGenPavingWear) + Code;
					return Out;
				};
				BrokenShare = Wear(TEXT("[branch] if (Share<0.02) return 0; return wear.Broken(Here.xy*0.01,Share);"), CMOT_Float1);
				UMaterialExpressionCustom* Under = Wear(TEXT("return wear.Under(Stone,Here.xy*0.01);"), CMOT_Float3);
				FCustomInput& Stone = Under->Inputs.AddDefaulted_GetRef();
				Stone.InputName = TEXT("Stone");
				Stone.Input.Connect(0, Sample(Material, Manifest.Rubble[0].Colour, RubbleRepeat, SAMPLERTYPE_Color, Y + 60));
				UMaterialExpressionLinearInterpolate* Laid = Node<UMaterialExpressionLinearInterpolate>(Material, 0, Y + 50);
				Laid->A.Connect(0, Albedo);
				Laid->B.Connect(0, Under);
				Laid->Alpha.Connect(0, BrokenShare);
				SurfaceAlbedo = Laid;
			}
			if (Layer.Name == GrassLayer)
			{
				SurfaceAlbedo = LawnSurface(Material, Albedo, MacroAlbedo, Lawn, TileCoords, LawnBlend, Manifest);
				if (Growth)
				{
					// The growth map marks the floor of a wood with height zero: there the finish is leaf litter,
					// the scan's own pattern in the colour of fallen leaves, mottled over a few metres.
					UMaterialExpressionCustom* Litter = Node<UMaterialExpressionCustom>(Material, -100, Y - 500);
					Litter->OutputType = CMOT_Float3;
					Litter->Inputs.Empty();
					for (const auto& Pair : {TPair<const TCHAR*, UMaterialExpression*>(TEXT("Lawn"), SurfaceAlbedo),
						TPair<const TCHAR*, UMaterialExpression*>(TEXT("Pattern"), Structure),
						TPair<const TCHAR*, UMaterialExpression*>(TEXT("Growth"), Sample(Material, Growth, Quads, SAMPLERTYPE_LinearColor, Y - 600)),
						TPair<const TCHAR*, UMaterialExpression*>(TEXT("Leaves"), Sample(Material, Leaves.Colour, LeavesRepeat, SAMPLERTYPE_Color, Y - 650)),
						TPair<const TCHAR*, UMaterialExpression*>(TEXT("LeavesTurned"), Sample(Material, Leaves.Colour, LeavesRepeat * 1.13f, SAMPLERTYPE_Color, Y - 700, 67.f)),
						TPair<const TCHAR*, UMaterialExpression*>(TEXT("LeavesBroad"), Sample(Material, Leaves.Colour, LeavesRepeat / 3.7f, SAMPLERTYPE_Color, Y - 720, 23.f)),
						TPair<const TCHAR*, UMaterialExpression*>(TEXT("LeavesBroader"), Sample(Material, Leaves.Colour, LeavesRepeat / 13.f, SAMPLERTYPE_Color, Y - 740, 131.f)),
						TPair<const TCHAR*, UMaterialExpression*>(TEXT("Eye"), GroundEye),
						TPair<const TCHAR*, UMaterialExpression*>(TEXT("Here"), GroundPosition)})
					{
						FCustomInput& Input = Litter->Inputs.AddDefaulted_GetRef();
						Input.InputName = Pair.Key;
						Input.Input.Connect(0, Pair.Value);
					}
					FCustomInput& WoodsInput = Litter->Inputs.AddDefaulted_GetRef();
					WoodsInput.InputName = TEXT("Woods");
					WoodsInput.Input.Connect(4, Sample(Material, Growth, Quads, SAMPLERTYPE_LinearColor, Y - 750));
					Litter->Code = FString(EnvGenWoodFloor) + TEXT(R"(float luma=dot(Pattern,float3(0.3,0.6,0.1));
// Last year's leaves, scanned: damp and dark in one place, dry and pale in the next.
float3 leaf=lerp(Leaves,LeavesTurned,turn);
// Leaves too small to see average to one flat tone, which reads as sand. Their heaps and hollows do not: the same scan
// laid broad carries those, faintly underfoot and fully by the time single leaves are lost. 0.102 is the scan's mean.
float away=distance(Here,Eye);
leaf*=lerp(1,clamp(pow(dot(LeavesBroad,float3(0.3,0.6,0.1))/0.102,1.7),0.25,2.0),lerp(0.2,1.0,smoothstep(300,1200,away)));
leaf*=lerp(1,clamp(pow(dot(LeavesBroader,float3(0.3,0.6,0.1))/0.102,1.7),0.3,1.8),smoothstep(1200,4000,away));
// The scan is of dry leaves on a bright day; on a wood's floor they are damp, duller and part rotted.
// Greyed alone they would go pink: old leaves go to tan.
leaf=lerp(dot(leaf,float3(0.3,0.6,0.1)),leaf,0.62)*float3(0.92,1.10,0.88)*lerp(0.36,0.76,smoothstep(0.28,0.72,n+edge*0.7))*clamp(1+edge*1.3,0.6,1.45);
// Out in the open the bare places are trodden earth, not fallen leaves.
leaf=lerp(leaf,lerp(float3(0.120,0.092,0.062),float3(0.170,0.133,0.092),n)*clamp(1+(luma-1)*1.2,0.5,1.5),smoothstep(0.3,0.8,Growth.g));
// Sward in a wood's shade is marked by a height below any open turf: thin, dull, and half hidden by litter,
// not the bright green of a lawn in the sun.
float shaded=smoothstep(0.3,0.8,Woods)*(1-wood);
float lawnLuma=dot(Lawn,float3(0.3,0.6,0.1));
float3 dull=lerp(leaf,lawnLuma*float3(0.95,1.0,0.55),0.2);
// No tuft roots until the growth map is whole again, a stride out from a bare spot: earth shows as far as that,
// and thins into the sward along a line as ragged as the grass.
float thin=1-Growth.r;
float trodden=smoothstep(0.003,0.12,thin+edge*0.3*saturate(thin*12))*smoothstep(0.55,0.75,Growth.g/max(thin,0.004))*(1-Woods);
float3 earth=lerp(float3(0.120,0.092,0.062),float3(0.170,0.133,0.092),n)*clamp(1+(luma-1)*1.2,0.5,1.5);
return lerp(lerp(lerp(Lawn,dull,shaded),leaf,wood),lerp(earth,lawnLuma*float3(0.95,1.0,0.55),0.2*n),trodden);)");
					SurfaceAlbedo = Litter;
				}
			}

			UMaterialExpression* NormalNear = Sample(Material, Layer.Normal, Repeat, SAMPLERTYPE_Normal, Y + 500);
			if (Layer.Name == GrassLayer && !Manifest.Turf.FieldGreen.IsEmpty())
			{
				UMaterialExpressionTextureSample* LeafNormal = Sample(Material, Lawn.Normal, float(Lawn.RepeatCm / QuadCm), SAMPLERTYPE_Normal, Y + 550);
				UMaterialExpressionCustom* FadeNormal = Node<UMaterialExpressionCustom>(Material, -100, Y + 550);
				FadeNormal->OutputType = CMOT_Float3;
				for (const auto& Pair : {TPair<const TCHAR*, UMaterialExpression*>(TEXT("Leaf"), LeafNormal),
					TPair<const TCHAR*, UMaterialExpression*>(TEXT("Scan"), NormalNear),
					TPair<const TCHAR*, UMaterialExpression*>(TEXT("FarBlend"), LawnBlend)})
				{
					FCustomInput& Input = FadeNormal->Inputs.AddDefaulted_GetRef();
					Input.InputName = Pair.Key;
					Input.Input.Connect(0, Pair.Value);
				}
				FadeNormal->Code = TEXT("return normalize(lerp(Leaf,Scan,FarBlend));");
				NormalNear = FadeNormal;
			}
			if (Layer.Name == GrassLayer && Growth)
			{
				UMaterialExpressionCustom* Curled = Node<UMaterialExpressionCustom>(Material, 0, Y + 650);
				Curled->OutputType = CMOT_Float3;
				Curled->Inputs.Empty();
				for (const auto& Pair : {TPair<const TCHAR*, UMaterialExpression*>(TEXT("Lawn"), NormalNear),
					TPair<const TCHAR*, UMaterialExpression*>(TEXT("Leaf"), Sample(Material, Leaves.Normal, LeavesRepeat, SAMPLERTYPE_Normal, Y + 650)),
					TPair<const TCHAR*, UMaterialExpression*>(TEXT("Growth"), Sample(Material, Growth, Quads, SAMPLERTYPE_LinearColor, Y + 700)),
					TPair<const TCHAR*, UMaterialExpression*>(TEXT("Here"), GroundPosition)})
				{
					FCustomInput& Input = Curled->Inputs.AddDefaulted_GetRef();
					Input.InputName = Pair.Key;
					Input.Input.Connect(0, Pair.Value);
				}
				// Where the colour is the turned scan this tilt is not its own, so it is held back there.
				Curled->Code = FString(EnvGenWoodFloor) + TEXT(R"(float2 lean=0;
// Leaves lie over roots, stones and hollows, so the floor is uneven by a few centimetres every stride and
// catches the light unevenly at any distance.
[branch] if (leafy>0.01) {
 #define H(q) frac(sin(dot(q,float2(127.1,311.7)))*43758.5453)
 for(int k=0;k<2;k++){ float size=k==0?95.0:31.0; float2 q=Here.xy/size+17.0*k; float2 j=floor(q), g=frac(q);
  float2 u=g*g*(3-2*g), du=6*g*(1-g); float a=H(j), b=H(j+float2(1,0)), c=H(j+float2(0,1)), d=H(j+float2(1,1));
  lean-=(k==0?13.0:5.0)/size*du*float2(lerp(b-a,d-c,u.y),lerp(c-a,d-b,u.x)); }
 #undef H
}
return normalize(lerp(Lawn,float3(Leaf.xy*lerp(1.3,0.5,turn)+lean,Leaf.z),leafy));)");
				NormalNear = Curled;
			}
			if (BedShare)
			{
				UMaterialExpressionLinearInterpolate* Smoothed = Node<UMaterialExpressionLinearInterpolate>(Material, 0, Y + 575);
				Smoothed->A.Connect(0, NormalNear);
				Smoothed->B.Connect(0, Sample(Material, Wash->Normal, WashRepeat, SAMPLERTYPE_Normal, Y + 625));
				Smoothed->Alpha.Connect(0, BedShare);
				NormalNear = Smoothed;
			}
			if (BrokenShare)
			{
				UMaterialExpressionLinearInterpolate* Stones = Node<UMaterialExpressionLinearInterpolate>(Material, 0, Y + 550);
				Stones->A.Connect(0, NormalNear);
				Stones->B.Connect(0, Sample(Material, Manifest.Rubble[0].Normal, RubbleRepeat, SAMPLERTYPE_Normal, Y + 600));
				Stones->Alpha.Connect(0, BrokenShare);
				NormalNear = Stones;
			}
			UMaterialExpressionTextureSample* RoughNear = Sample(Material, Layer.Rough, Repeat, SAMPLERTYPE_LinearGrayscale, Y + 750);
			UMaterialExpressionTextureSample* RoughFar = Sample(Material, Layer.Rough, Repeat * 2.3f, SAMPLERTYPE_LinearGrayscale, Y + 1000, 31.f);
			UMaterialExpressionTextureSample* Relief = Sample(Material, Layer.Relief, Repeat, SAMPLERTYPE_LinearGrayscale, Y + 1250);

			// This class's weight, moved a little by its relief, cut to a sharp edge at one half.
			UMaterialExpressionLandscapeLayerSample* Weight = Node<UMaterialExpressionLandscapeLayerSample>(Material, 0, Y);
			Weight->ParameterName = Layer.Name;
			Weight->PreviewWeight = Row == 0 ? 1 : 0;
			UMaterialExpression* SurfaceWeight = Weight;
			if (NativeMasks && OriginalWeights && !Manifest.bProcfillSurfaceOverride)
			{
				UMaterialExpressionComponentMask* Own = Node<UMaterialExpressionComponentMask>(Material, -400, Y + 100);
				Own->Input.Connect(0, NativeMasks);
				Own->R = Layer.Name == GrassLayer;
				Own->G = Layer.Name == PavedLayer;
				Own->B = Layer.Name == SoilLayer;
				Own->A = false;
				UMaterialExpressionDivide* Share = Node<UMaterialExpressionDivide>(Material, -200, Y + 100);
				Share->A.Connect(0, Own);
				UMaterialExpressionAdd* SafeCoverage = Node<UMaterialExpressionAdd>(Material, -400, Y + 200);
				SafeCoverage->A.Connect(0, NativeCoverage);
				SafeCoverage->ConstB = 0.0001f;
				Share->B.Connect(0, SafeCoverage);
				UMaterialExpressionLinearInterpolate* Replace = Node<UMaterialExpressionLinearInterpolate>(Material, 0, Y + 100);
				UMaterialExpressionComponentMask* Original = Node<UMaterialExpressionComponentMask>(Material, -200, Y + 200);
				Original->Input.Connect(0, OriginalWeights);
				Original->R = Layer.Name == GrassLayer;
				Original->G = Layer.Name == PavedLayer;
				Original->B = Layer.Name == SoilLayer;
				Original->A = false;
				Replace->A.Connect(0, Original);
				Replace->B.Connect(0, Share);
				Replace->Alpha.Connect(0, NativeInfluence);
				SurfaceWeight = Replace;
			}

			UMaterialExpressionMultiply* ReliefShift = Node<UMaterialExpressionMultiply>(Material, 0, Y + 100);
			ReliefShift->A.Connect(0, Relief);
			ReliefShift->ConstB = ReliefInfluence;
			const auto Sharpen = [&](UMaterialExpression* Input, float Width, int32 X)
			{
				UMaterialExpressionAdd* Lifted = Node<UMaterialExpressionAdd>(Material, X, Y);
				Lifted->A.Connect(0, Input);
				Lifted->B.Connect(0, ReliefShift);
				UMaterialExpressionAdd* Centred = Node<UMaterialExpressionAdd>(Material, X + 50, Y);
				Centred->A.Connect(0, Lifted);
				Centred->ConstB = -ReliefInfluence / 2;
				UMaterialExpressionSmoothStep* Cut = Node<UMaterialExpressionSmoothStep>(Material, X + 100, Y);
				Cut->Value.Connect(0, Centred);
				// Grass gives way a little before its blades do, so the last blades overhang the paving instead of
				// standing behind a rim of bare grass-coloured ground.
				const float Centre = Layer.Name == GrassLayer ? 0.5f + EdgeUnderBlades : 0.5f - EdgeUnderBlades;
				Cut->ConstMin = Centre - Width;
				Cut->ConstMax = Centre + Width;
				return Cut;
			};
			UMaterialExpression* Cut = Sharpen(SurfaceWeight, EdgeSharpness, 100);

			// A little of the plain weight keeps the sum above zero where no class reaches one half.
			UMaterialExpressionMultiply* Floor = Node<UMaterialExpressionMultiply>(Material, 200, Y + 100);
			Floor->A.Connect(0, SurfaceWeight);
			Floor->ConstB = 0.001f;
			UMaterialExpressionAdd* Sharp = Node<UMaterialExpressionAdd>(Material, 250, Y);
			Sharp->A.Connect(0, Cut);
			Sharp->B.Connect(0, Floor);
			UMaterialExpression* Composed = Sharp;
			if (NearWeights)
			{
				UMaterialExpressionCustom* Boundary = Node<UMaterialExpressionCustom>(Material, 300, Y + 200);
				Boundary->OutputType = CMOT_Float1;
				Boundary->Inputs.Empty();
				for (const auto& Pair : {TPair<const TCHAR*, UMaterialExpression*>(TEXT("Near"), NearWeights), TPair<const TCHAR*, UMaterialExpression*>(TEXT("Far"), Sharp),
					TPair<const TCHAR*, UMaterialExpression*>(TEXT("Here"), GroundPosition), TPair<const TCHAR*, UMaterialExpression*>(TEXT("Eye"), GroundEye)})
				{
					FCustomInput& Input = Boundary->Inputs.AddDefaulted_GetRef();
					Input.InputName = Pair.Key;
					Input.Input.Connect(0, Pair.Value);
				}
				const TCHAR* Channel = Layer.Name == GrassLayer ? TEXT("r") : Layer.Name == PavedLayer ? TEXT("g") : TEXT("b");
				// Reserve the shared grass-majority boundary, then partition its complement between paving and soil.
				Boundary->Code = FString::Printf(TEXT("float grass=smoothstep(0.495,0.505,Near.r); float paved=smoothstep(0.495,0.505,Near.g/max(Near.g+Near.b,0.0001)); float3 weights=float3(grass,(1-grass)*paved,(1-grass)*(1-paved)); return lerp(weights.%s,Far,smoothstep(1500,3000,distance(Here,Eye)));"), Channel);
				Composed = Boundary;
			}

			const auto Weighted = [&](UMaterialExpression* Input, int32 X)
			{
				UMaterialExpressionMultiply* Out = Node<UMaterialExpressionMultiply>(Material, X, Y);
				Out->A.Connect(0, Input);
				Out->B.Connect(0, Composed);
				return Out;
			};
			ColourSum = Combine(ColourSum, Weighted(SurfaceAlbedo, 300), 350, Y);
			NormalSum = Combine(NormalSum, Weighted(NormalNear, 300), 350, Y + 300);
			RoughSum = Combine(RoughSum, Weighted(Mix(RoughNear, RoughFar, -400, Y + 900), 300), 350, Y + 600);
			WeightSum = Combine(WeightSum, Composed, 350, Y + 900);
			if (Layer.Name == GrassLayer)
			{
				GrassSharp = NearWeights ? Composed : Cut;
				GrassWeight = Weight;
				// Placement uses the imported native-blended weights without virtual-texture sampling in the grass pass.
				UMaterialExpressionCustom* Majority = Node<UMaterialExpressionCustom>(Material, 1500, Y);
				Majority->OutputType = CMOT_Float1;
				FCustomInput& Support = Majority->Inputs.AddDefaulted_GetRef();
				Support.InputName = TEXT("Weight");
				Support.Input.Connect(0, Weight);
				Majority->Code = TEXT("return Weight > 0.5 ? 1 : 0;");
				GrassPlacement = Majority;
			}
			++Row;
		}
		UMaterialExpressionAdd* SafeSum = Node<UMaterialExpressionAdd>(Material, 450, 900);
		SafeSum->A.Connect(0, WeightSum);
		SafeSum->ConstB = 1e-4f;
		UMaterialExpressionDivide* Colour = Node<UMaterialExpressionDivide>(Material, 500, 0);
		Colour->A.Connect(0, ColourSum);
		Colour->B.Connect(0, SafeSum);
		UMaterialExpressionDivide* Normal = Node<UMaterialExpressionDivide>(Material, 500, 300);
		Normal->A.Connect(0, NormalSum);
		Normal->B.Connect(0, SafeSum);
		UMaterialExpressionDivide* Rough = Node<UMaterialExpressionDivide>(Material, 500, 600);
		Rough->A.Connect(0, RoughSum);
		Rough->B.Connect(0, SafeSum);
		if (!GrassTypes.IsEmpty())
		{
			UMaterialExpressionTextureSample* GrowthAt = Sample(Material, Growth, Quads, SAMPLERTYPE_LinearColor, 900);
			UMaterialExpressionLandscapeGrassOutput* Output = Node<UMaterialExpressionLandscapeGrassOutput>(Material, 300, 900);
			Output->GrassTypes.Empty();
			UMaterialExpressionTextureSample* StreetscapeAllowed = nullptr;
			if (StreetscapeMask)
			{
				StreetscapeAllowed = Sample(Material, StreetscapeMask, Quads, SAMPLERTYPE_LinearGrayscale, 1100);
				auto* Allowed = Node<UMaterialExpressionMultiply>(Material, 200, 1000);
				Allowed->A.Connect(0, GrassPlacement);
				// Tufts are planted a stride past the edge as well, and each is then kept or not by where its own root lies:
				// thinned out by the coarse planting grid instead, a lawn would stop short of the slab beside it.
				UMaterialExpressionTextureObject* Edges = Node<UMaterialExpressionTextureObject>(Material, 0, 1050);
				Edges->Texture = StreetscapeMask;
				Edges->SamplerType = SAMPLERTYPE_LinearGrayscale;
				UMaterialExpressionCustom* Near = Node<UMaterialExpressionCustom>(Material, 100, 1050);
				Near->OutputType = CMOT_Float1;
				Near->Inputs.Empty();
				FCustomInput& EdgesIn = Near->Inputs.AddDefaulted_GetRef();
				EdgesIn.InputName = TEXT("Edges");
				EdgesIn.Input.Connect(0, Edges);
				FCustomInput& UvIn = Near->Inputs.AddDefaulted_GetRef();
				UvIn.InputName = TEXT("Uv");
				UvIn.Input = StreetscapeAllowed->Coordinates;
				Near->Code = FString::Printf(TEXT("float wide,high; Edges.GetDimensions(wide,high); int2 at=int2(Uv*float2(wide,high)); int far=max(1,int(ceil(%.8f*wide)));"
					" float open=0; for (int y=-1;y<=1;y++) for (int x=-1;x<=1;x++) open=max(open,Edges.Load(int3(at+int2(x,y)*far,0)).r); return step(0.5,open);"),
					60.0 / (Quads * Manifest.Tile.Scale.X));
				Allowed->B.Connect(0, Near);
				GrassPlacement = Allowed;
			}
			for (int32 Index = 0; Index < GrassTypes.Num(); ++Index)
			{
				const bool bTall = Manifest.Turf.Varieties[Index].Name == FName(TEXT("tall"));
				UMaterialExpressionMultiply* Density = Node<UMaterialExpressionMultiply>(Material, 100, 900 + Index * 100);
				Density->A.Connect(0, GrassPlacement);
				UMaterialExpressionCustom* Support = Node<UMaterialExpressionCustom>(Material, 0, 900 + Index * 100);
				Support->OutputType = CMOT_Float1;
				Support->Inputs.Empty();
				FCustomInput& GrowthInput = Support->Inputs.AddDefaulted_GetRef();
				GrowthInput.InputName = TEXT("Growth");
				GrowthInput.Input.Connect(0, GrowthAt);
				// Bilinear samples between a supported cell and an excluded cell must not regrow partial tufts.
				Support->Code = bTall ? TEXT("return Growth.g * step(0.999, Growth.r);") : TEXT("return step(0.999, Growth.r);");
				if (LiesFlat(Manifest.Turf.Varieties[Index].Name))
				{
					// Weeds come up in colonies, and leaves gather in drifts under trees, along edges and on a wood's floor.
					FCustomInput& TileInput = Support->Inputs.AddDefaulted_GetRef();
					TileInput.InputName = TEXT("Tile");
					TileInput.Input.Connect(0, TileCoords);
					FCustomInput& WoodsInput = Support->Inputs.AddDefaulted_GetRef();
					WoodsInput.InputName = TEXT("Woods");
					WoodsInput.Input.Connect(4, GrowthAt);
					Support->Code = FString::Printf(TEXT(R"(#define H(q) frac(sin(dot(q,float2(127.1,311.7)))*43758.5453)
#define VN(p,o) { float2 i=floor(p), f=frac(p); f=f*f*(3-2*f); o=lerp(lerp(H(i),H(i+float2(1,0)),f.x),lerp(H(i+float2(0,1)),H(i+float2(1,1)),f.x),f.y); }
float2 m=Tile*%.6f+%.1f;
float a; VN(m/2.3,a); float b; VN(m/9.0+7.0,b);
#undef VN
#undef H
float patch=a*0.55+b*0.45;
%s)"), Manifest.TileSizeCm / 100, 13.7 * Index, Manifest.Turf.Varieties[Index].Name == FName(TEXT("litter"))
						? TEXT("return max(0.33*smoothstep(0.25,0.75,patch)*smoothstep(0.30,0.80,Growth.g)*step(0.999,Growth.r),(0.35+0.65*smoothstep(0.25,0.65,patch))*(1-smoothstep(0.02,0.10,Growth.b))*(1-smoothstep(0.3,0.8,Growth.g)));")
						: OnWoodFloor(Manifest.Turf.Varieties[Index].Name)
							? *FString::Printf(TEXT("float shade=smoothstep(0.4,0.9,Woods); return shade*%s;"),
								Manifest.Turf.Varieties[Index].Name == FName(TEXT("fern")) ? TEXT("smoothstep(0.52,0.70,patch)")
								: Manifest.Turf.Varieties[Index].Name == FName(TEXT("fallen")) ? TEXT("(0.35+0.65*smoothstep(0.30,0.60,patch))")
								: Manifest.Turf.Varieties[Index].Name == FName(TEXT("branch")) ? TEXT("(0.35+0.65*patch)") : TEXT("(0.15+0.85*smoothstep(0.32,0.66,patch))"))
						: TEXT("return (0.06+0.94*smoothstep(0.52,0.68,patch))*step(0.999,Growth.r);"));
				}
				if (Manifest.Turf.Varieties[Index].Name == FName(TEXT("near")) && RootFallback)
				{
					if (NearWeights)
					{
						UMaterialExpressionCustom* NearPlacement = Node<UMaterialExpressionCustom>(Material, -100, 900 + Index * 100);
						NearPlacement->OutputType = CMOT_Float1;
						NearPlacement->Inputs.Empty();
						FCustomInput& WeightInput = NearPlacement->Inputs.AddDefaulted_GetRef();
						WeightInput.InputName = TEXT("Weights");
						WeightInput.Input.Connect(0, NearWeights);
						// Grass maps interpolate vertex weights. Expand tuft eligibility, while individual roots use the true boundary.
						const FTuftVariety& Near = Manifest.Turf.Varieties[Index];
						const double PadUv = (QuadCm + 14 + double(Near.RadiusCm) * Near.ScaleMax) / Manifest.TileSizeCm;
						FString Eligible = TEXT("Weights.r");
						for (int32 Y = -1; Y <= 1; ++Y)
						{
							for (int32 X = -1; X <= 1; ++X)
							{
								if (X == 0 && Y == 0) continue;
								UMaterialExpressionCustom* NeighbourUv = Node<UMaterialExpressionCustom>(Material, -300, 1000);
								NeighbourUv->OutputType = CMOT_Float2;
								NeighbourUv->Inputs.Empty();
								FCustomInput& UvInput = NeighbourUv->Inputs.AddDefaulted_GetRef();
								UvInput.InputName = TEXT("UV");
								UvInput.Input.Connect(0, TileCoords);
								NeighbourUv->Code = FString::Printf(TEXT("return UV+float2(%.12f,%.12f);"), X * PadUv, Y * PadUv);
								FCustomInput& Neighbour = NearPlacement->Inputs.AddDefaulted_GetRef();
								Neighbour.InputName = FName(*FString::Printf(TEXT("Neighbour%d"), NearPlacement->Inputs.Num()));
								Neighbour.Input.Connect(0, NearSurfaceWeights(Material, NeighbourUv, RootBoundary, RootFallback, Manifest));
								Eligible = FString::Printf(TEXT("max(%s,%s.r)"), *Eligible, *Neighbour.InputName.ToString());
							}
						}
						NearPlacement->Code = FString::Printf(TEXT("return %s>0.5 ? 1 : 0;"), *Eligible);
						if (StreetscapeAllowed)
						{
							// Near placement replaces GrassPlacement, so it must keep the streetscape exclusion.
							auto* NearAllowed = Node<UMaterialExpressionMultiply>(Material, -50, 900 + Index * 100);
							NearAllowed->A.Connect(0, NearPlacement);
							NearAllowed->B.Connect(1, StreetscapeAllowed);
							Density->A.Connect(0, NearAllowed);
						}
						else Density->A.Connect(0, NearPlacement);
					}
					// Individual roots clip the near layer; whole-tuft clearance remains for distant varieties.
					Density->ConstB = 1;
				}
				else Density->B.Connect(0, Support);
				FGrassInput& Input = Output->GrassTypes.AddDefaulted_GetRef();
				Input.Name = Manifest.Turf.Varieties[Index].Name;
				Input.GrassType = GrassTypes[Index];
				Input.Input.Connect(0, Density);
			}
		}

		UMaterialEditingLibrary::ConnectMaterialProperty(Colour, TEXT(""), MP_BaseColor);
		if (ProcfillDebug && Manifest.bProcfillDebugView)
		{
			Material->SetShadingModel(MSM_Unlit);
			UMaterialExpressionDivide* Visible = Node<UMaterialExpressionDivide>(Material, -1000, -1500);
			Visible->A.Connect(0, Sample(Material, ProcfillDebug, Quads, SAMPLERTYPE_LinearColor, -1500));
			Visible->B.Connect(0, Node<UMaterialExpressionEyeAdaptation>(Material, -1200, -1700));
			UMaterialEditingLibrary::ConnectMaterialProperty(Visible, TEXT(""), MP_EmissiveColor);
		}
		UMaterialEditingLibrary::ConnectMaterialProperty(Normal, TEXT(""), MP_Normal);
		// Outdoor ground is matt: soil, turf, asphalt and weathered concrete all scatter light widely. A scan of a
		// smooth surface would mirror a low sun across a whole lot, so its roughness only varies the top of the range.
		UMaterialExpressionLinearInterpolate* Matt = Node<UMaterialExpressionLinearInterpolate>(Material, 300, 300);
		Matt->ConstA = 0.82f;
		Matt->ConstB = 1.0f;
		Matt->Alpha.Connect(0, Rough);
		UMaterialEditingLibrary::ConnectMaterialProperty(Matt, TEXT(""), MP_Roughness);
		UMaterialExpression* GroundSpecular = MattWithDistance(Material, GroundPosition, GroundEye, 0.3f, 0.05f, 400, 4000, 300, 400);
		UMaterialEditingLibrary::ConnectMaterialProperty(GroundSpecular, TEXT(""), MP_Specular);
		UMaterialExpressionTextureObject* TracksMap = nullptr;
		{
			TracksMap = Node<UMaterialExpressionTextureObject>(Material, 300, 1680);
			TracksMap->Texture = EnvGenTracksMap();
			TracksMap->SamplerType = SAMPLERTYPE_LinearColor;
			// The ground's true shape, finer than its height map: potholes and cracks, stones and clods as the scans
			// measured them. Turf stays put under its blades. A road's own mesh lies over the ground, so where the road
			// has a hole the ground gives way under it by a little more.
			const FLayer* Soil = Manifest.Layers.FindByPredicate([](const FLayer& Layer) { return Layer.Name == SoilLayer; });
			const FLayer* Paved = Manifest.Layers.FindByPredicate([](const FLayer& Layer) { return Layer.Name == PavedLayer; });
			// Worked out twice: once for the geometry, and once for each pixel, to know how far it lies under water.
			for (const bool bGeometry : {true, false})
			{
			UMaterialExpressionCustom* Shape = Node<UMaterialExpressionCustom>(Material, 500, 1300);
			Shape->OutputType = CMOT_Float1;
			Shape->Inputs.Empty();
			const auto ShapeInput = [&](const TCHAR* Name, UMaterialExpression* Value, int32 Pin = 0)
			{
				FCustomInput& Input = Shape->Inputs.AddDefaulted_GetRef();
				Input.InputName = Name;
				Input.Input.Connect(Pin, Value);
			};
			// A place may have no paving, or no bare soil, at all: there its share is nothing and its relief is flat.
			const auto Fixed = [&](float Value) -> UMaterialExpression*
			{
				UMaterialExpressionConstant* Out = Node<UMaterialExpressionConstant>(Material, 300, 1300);
				Out->R = Value;
				return Out;
			};
			const auto Weight = [&](FName Name, const FLayer* Layer) -> UMaterialExpression*
			{
				if (!Layer)
				{
					return Fixed(0.f);
				}
				UMaterialExpressionLandscapeLayerSample* Out = Node<UMaterialExpressionLandscapeLayerSample>(Material, 300, 1300);
				Out->ParameterName = Name;
				return Out;
			};
			const auto Height = [&](const FLayer& From, int32 Y)
			{
				UMaterialExpressionTextureSample* Out = Sample(Material, From.Relief, float(From.Scan.SizeCm / QuadCm), SAMPLERTYPE_LinearGrayscale, Y);
				Out->MipValueMode = TMVM_MipLevel;
				// Finer than a few millimetres it is the scan's own noise: raised, it would stand up from a pebble as fur.
				Out->ConstMipValue = Manifest.Washes ? 3 : 1;
				return Out;
			};
			ShapeInput(TEXT("Here"), GroundPosition);
			ShapeInput(TEXT("PavedShare"), Weight(PavedLayer, Paved));
			ShapeInput(TEXT("SoilShare"), Weight(SoilLayer, Soil));
			ShapeInput(TEXT("PavedHeight"), Paved ? Height(*Paved, 1350) : Fixed(0.5f), Paved ? 1 : 0);
			ShapeInput(TEXT("SoilHeight"), Soil ? Height(*Soil, 1400) : Fixed(0.5f), Soil ? 1 : 0);
			ShapeInput(TEXT("StoneHeight"), Height(Manifest.Rubble[0], 1450), 1);
			if (Manifest.Washes)
			{
				UMaterialExpressionTextureSample* Bed = Sample(Material, Manifest.Washes, Quads, SAMPLERTYPE_LinearGrayscale, 1530);
				Bed->MipValueMode = TMVM_MipLevel;
				Bed->ConstMipValue = 0;
				ShapeInput(TEXT("Bed"), Bed, 1);
			}
			if (Growth)
			{
				const FLayer& Leaves = *Manifest.Rubble.FindByPredicate([](const FLayer& Each) { return Each.Name == FName(TEXT("leaves")); });
				ShapeInput(TEXT("LeafHeight"), Height(Leaves, 1475), 1);
				UMaterialExpressionTextureSample* GrowthHere = Sample(Material, Growth, Quads, SAMPLERTYPE_LinearColor, 1480);
				GrowthHere->MipValueMode = TMVM_MipLevel;
				GrowthHere->ConstMipValue = 0;
				ShapeInput(TEXT("Growth"), GrowthHere);
			}
			if (StreetscapeMask)
			{
				UMaterialExpressionTextureSample* Clear = Sample(Material, StreetscapeMask, Quads, SAMPLERTYPE_LinearGrayscale, 1500);
				Clear->MipValueMode = TMVM_MipLevel;
				Clear->ConstMipValue = 0;
				ShapeInput(TEXT("Clear"), Clear, 1);
			}
			if (Manifest.Basins)
			{
				UMaterialExpressionTextureSample* Basin = Sample(Material, Manifest.Basins, Quads, SAMPLERTYPE_LinearGrayscale, 1550);
				Basin->MipValueMode = TMVM_MipLevel;
				Basin->ConstMipValue = 0;
				ShapeInput(TEXT("Basin"), Basin, 1);
			}
			ShapeInput(TEXT("Puddles"), LiveCondition(Material, TEXT("Puddles"), 300, 1600));
			ShapeInput(TEXT("Wet"), LiveCondition(Material, TEXT("Wetness"), 300, 1650));
			ShapeInput(TEXT("Tracks"), TracksMap);
			ShapeInput(TEXT("TracksX"), LiveCondition(Material, TEXT("TracksX"), 300, 1700));
			ShapeInput(TEXT("TracksY"), LiveCondition(Material, TEXT("TracksY"), 300, 1750));
			Shape->Code = FString(EnvGenPavingWear) + FString::Printf(TEXT(R"(
float2 p=Here.xy*0.01; float rise=0;
[branch] if (%s<0.5) { float2 hole=wear.Hole(p); rise=-(hole.x*100.0+3.0*saturate(hole.y*2.0)); }
else [branch] if (PavedShare>0.45) {
 float broken=wear.Broken(p,PavedShare);
 rise=-100.0*wear.Dent(p,PavedShare,0.0015)+lerp((PavedHeight-0.5)*0.5,(StoneHeight-0.35)*3.2,broken);
}
else if (SoilShare>0.02) rise=((SoilHeight-0.5)*%s+wear.Lumps(p))*smoothstep(0.35,0.7,SoilShare);
float basin=%s, earth=%s<0.5?0.0:(PavedShare>0.45?wear.Broken(p,PavedShare)*0.5:smoothstep(0.35,0.7,SoilShare)), dried=earth>0.6?wear.Dried(p,basin)*(1.0-saturate(Wet*2.5))*%s:0.0;
rise-=dried*0.9;
[branch] if (earth>0.05) rise+=earth*wear.Pressed(Tracks,TracksSampler,Here.xy-float2(TracksX,TracksY));
)"), StreetscapeMask ? TEXT("Clear") : TEXT("1"), Manifest.Washes ? TEXT("lerp(2.6,0.7,smoothstep(0.3,0.7,Bed))") : TEXT("2.6"), Manifest.Basins ? *FString::Printf(TEXT("Basin*%.4f"), Manifest.BasinsFullCm) : TEXT("0.0"), StreetscapeMask ? TEXT("Clear") : TEXT("1"),
				// Clay cracks, gravel does not: on stony desert only where water has stood and left its silt.
				Manifest.Washes ? TEXT("smoothstep(0.6,2.0,basin)") : TEXT("1.0"));
			if (Growth)
			{
				// Leaves lie a few deep on a wood's floor: curled edges stand up, and there are gaps between them.
				Shape->Code += FString(TEXT("[branch] if (PavedShare+SoilShare<0.3")) + (StreetscapeMask ? TEXT(" && Clear>0.5") : TEXT("")) + TEXT(") {\n") + EnvGenWoodFloor
					+ TEXT("rise+=leafy*(LeafHeight-0.45)*4.0*lerp(1.0,0.4,turn); }\n");
			}
			if (!bGeometry)
			{
				Shape->Desc = EnvGenLowDesc();
				Shape->Code += TEXT("Earth=earth; Split=dried; return basin-rise;");
				for (const TCHAR* Name : {TEXT("Earth"), TEXT("Split")})
				{
					FCustomOutput& Output = Shape->AdditionalOutputs.AddDefaulted_GetRef();
					Output.OutputName = Name;
					Output.OutputType = CMOT_Float1;
				}
				Shape->RebuildOutputs();
				// The weather pass finds this node by its name, so nothing here connects to it.
				continue;
			}
			// Water lies level: the geometry rises to its surface where the ground is below it.
			Shape->Code += FString::Printf(TEXT("[branch] if (Puddles>0.02) rise=max(rise,basin-%s);\nreturn saturate(%.4f+rise/%.4f);"), EnvGenWaterDown, EnvGenGroundRest, EnvGenGroundRangeCm);
			UMaterialEditingLibrary::ConnectMaterialProperty(Shape, TEXT(""), MP_Displacement);
			}
			Material->bEnableTessellation = true;
			// Displacement is measured before the landscape's own scale of height.
			Material->DisplacementScaling.Magnitude = float(EnvGenGroundRangeCm / Manifest.Tile.Scale.Z);
			Material->DisplacementScaling.Center = EnvGenGroundRest;
			Material->bEnableDisplacementFade = true;
			Material->DisplacementFadeRange.StartSizePixels = 6.f;
			Material->DisplacementFadeRange.EndSizePixels = 2.f;
			Material->SetUsageByFlag(MATUSAGE_Nanite, true);
		}
		{
			UMaterialExpressionCustom* UnevenNormal = Node<UMaterialExpressionCustom>(Material, 500, 1000);
			UnevenNormal->OutputType = CMOT_Float3;
			UnevenNormal->Inputs.Empty();
			const auto NormalInput = [&](const TCHAR* Name, UMaterialExpression* Value)
			{
				FCustomInput& Input = UnevenNormal->Inputs.AddDefaulted_GetRef();
				Input.InputName = Name;
				Input.Input.Connect(0, Value);
			};
			NormalInput(TEXT("Here"), GroundPosition);
			NormalInput(TEXT("Eye"), GroundEye);
			NormalInput(TEXT("ScanNormal"), Normal);
			// A desert has no lawn and a wood no paving: a class the place lacks has no share anywhere.
			const auto ShareOf = [&](FName Name, int32 Y) -> UMaterialExpression*
			{
				if (!Manifest.Layers.ContainsByPredicate([&](const FLayer& Layer) { return Layer.Name == Name; }))
				{
					return Node<UMaterialExpressionConstant>(Material, 300, Y);
				}
				UMaterialExpressionLandscapeLayerSample* Out = Node<UMaterialExpressionLandscapeLayerSample>(Material, 300, Y);
				Out->ParameterName = Name;
				return Out;
			};
			NormalInput(TEXT("Grass"), GrassSharp ? GrassSharp : Node<UMaterialExpressionConstant>(Material, 300, 1025));
			NormalInput(TEXT("Paved"), ShareOf(PavedLayer, 1050));
			NormalInput(TEXT("Soil"), ShareOf(SoilLayer, 1075));
			NormalInput(TEXT("Tracks"), TracksMap);
			NormalInput(TEXT("TracksX"), LiveCondition(Material, TEXT("TracksX"), 300, 1700));
			NormalInput(TEXT("TracksY"), LiveCondition(Material, TEXT("TracksY"), 300, 1750));
			UnevenNormal->Code = FString(EnvGenPavingWear) + EnvGenPavingView + TEXT(R"(
float2 tilt=0;
[branch] if (Paved>0.45 && pixel<0.06) tilt=wear.Tilt(p,Paved,pixel);
float earth=smoothstep(0.35,0.7,Soil);
[branch] if (earth>0.05 && pixel<0.08) { float e=max(0.012,pixel); float2 at=Here.xy-float2(TracksX,TracksY);
 float3 h=float3(wear.Lumps(p)+wear.Pressed(Tracks,TracksSampler,at),wear.Lumps(p+float2(e,0))+wear.Pressed(Tracks,TracksSampler,at+float2(e*100,0)),wear.Lumps(p+float2(0,e))+wear.Pressed(Tracks,TracksSampler,at+float2(0,e*100)));
 tilt-=clamp((h.yz-h.x)*0.01/e,-1.5,1.5)*earth*saturate(0.08/pixel-0.6); }
float a=Here.x*0.027+Here.y*0.013, b=Here.y*0.039-Here.x*0.011;
float2 rise=0.65*float2(0.027*cos(a)*sin(b)-0.011*sin(a)*cos(b),0.013*cos(a)*sin(b)+0.039*sin(a)*cos(b));
float close=1-smoothstep(600,1800,distance(Here,Eye));
return normalize(float3(ScanNormal.xy*lerp(1,1.8,close)-rise*Grass+tilt,ScanNormal.z));
)");
			UMaterialEditingLibrary::ConnectMaterialProperty(UnevenNormal, TEXT(""), MP_Normal);
		}
		if (GrassWeight)
		{
			UMaterialExpressionCustom* Relief = Node<UMaterialExpressionCustom>(Material, 500, 1100);
			Relief->OutputType = CMOT_Float3;
			Relief->Inputs.Empty();
			FCustomInput& Place = Relief->Inputs.AddDefaulted_GetRef();
			Place.InputName = TEXT("Here");
			Place.Input.Connect(0, GroundPosition);
			FCustomInput& Grass = Relief->Inputs.AddDefaulted_GetRef();
			Grass.InputName = TEXT("Grass");
			Grass.Input.Connect(0, GrassWeight);
			Relief->Code = TEXT("return float3(0,0,Grass*0.65*sin(Here.x*0.027+Here.y*0.013)*sin(Here.y*0.039-Here.x*0.011));");
			UMaterialEditingLibrary::ConnectMaterialProperty(Relief, TEXT(""), MP_WorldPositionOffset);
		}
		UMaterialEditingLibrary::RecompileMaterial(Material);
		return Material;
	}

	/** Decode a surface's heightmap and colour map. False, with a logged reason, when either is unusable. */
	bool DecodeSurface(const FManifest& Manifest, const FSurface& Surface, TArray64<uint8>& HeightBytes, TArray64<uint8>& ColourBytes, FIntPoint& ColourSize)
	{
		int32 Width = 0, Height = 0;
		if (!DecodePng(Manifest.Directory / Surface.HeightmapFile, ERGBFormat::Gray, 16, HeightBytes, Width, Height) || Width != Surface.Vertices ||
			Height != Surface.Vertices)
		{
			UE_LOG(LogEnvGen, Error, TEXT("%s is not a %dx%d 16-bit grey PNG"), *Surface.HeightmapFile, Surface.Vertices, Surface.Vertices);
			return false;
		}
		if (!DecodePng(Manifest.Directory / Surface.ColourFile, ERGBFormat::BGRA, 8, ColourBytes, ColourSize.X, ColourSize.Y))
		{
			UE_LOG(LogEnvGen, Error, TEXT("cannot decode %s"), *Surface.ColourFile);
			return false;
		}
		return true;
	}

	/** Import one surface as a Landscape, painted with the layers' weightmaps. */
	ALandscape* ImportLandscape(UWorld* World, const TCHAR* Label, const FSurface& Surface, const TArray64<uint8>& HeightBytes, UMaterial* Material, int32 Stencil,
		const TArray<FLayer>& Layers)
	{
		const int32 Vertices = Surface.Vertices;
		TArray<uint16> Heights;
		Heights.SetNumUninitialized(Vertices * Vertices);
		FMemory::Memcpy(Heights.GetData(), HeightBytes.GetData(), Heights.Num() * sizeof(uint16));

		TMap<FGuid, TArray<uint16>> HeightsPerLayer;
		HeightsPerLayer.Add(FGuid(), MoveTemp(Heights));
		TMap<FGuid, TArray<FLandscapeImportLayerInfo>> WeightsPerLayer;
		TArray<FLandscapeImportLayerInfo>& Weights = WeightsPerLayer.Add(FGuid());

		ALandscape* Landscape = World->SpawnActor<ALandscape>(Surface.LocationCm, FRotator::ZeroRotator);
		Landscape->SetActorLabel(Label);
		Landscape->SetActorRelativeScale3D(Surface.Scale);
		Landscape->LandscapeMaterial = Material;
		Landscape->bRenderCustomDepth = true;
		Landscape->CustomDepthStencilValue = Stencil;
		for (const FLayer& Layer : Layers)
		{
			FLandscapeImportLayerInfo& Painted = Weights.Emplace_GetRef(Layer.Name);
			Painted.LayerInfo = Layer.Info;
			Painted.LayerData.Append(Layer.Weights.GetData(), Layer.Weights.Num());
			// A weightmap for a layer the Landscape does not list as a target is dropped on import.
			Landscape->AddTargetLayer(Layer.Name, FLandscapeTargetLayerSettings(Layer.Info), false);
		}
		Landscape->Import(FGuid::NewGuid(), 0, 0, Vertices - 1, Vertices - 1, Surface.SectionsPerComponent, Surface.SectionQuads, HeightsPerLayer, nullptr,
			WeightsPerLayer, ELandscapeImportAlphamapType::Additive, TArrayView<const FLandscapeLayer>());

		ULandscapeInfo* Info = Landscape->GetLandscapeInfo();
		check(Info);
		Info->UpdateLayerInfoMap(Landscape);
		Landscape->RegisterAllComponents();
		return Landscape;
	}

	/** The surround's material: its own colour map across it, and nothing finer. It is only ever seen from far away. */
	UMaterial* MakeSurroundMaterial(UTexture2D* Colour, int32 Quads, float AlbedoScale, TArray<UPackage*>& Packages, bool bGeometry = false)
	{
		UMaterial* Material = NewAsset<UMaterial>(bGeometry ? TEXT("M_Context") : TEXT("M_Surround"), Packages);
		UMaterialExpressionMultiply* Albedo = Node<UMaterialExpressionMultiply>(Material, -300, 0);
		Albedo->ConstB = AlbedoScale;
		if (bGeometry)
		{
			auto* Face = Node<UMaterialExpressionVertexColor>(Material, -600, 150);
			UMaterialEditingLibrary::ConnectMaterialProperty(Face, TEXT(""), MP_BaseColor);
		}
		else
		{
			Albedo->A.Connect(0, Sample(Material, Colour, Quads, SAMPLERTYPE_Color, 0));
			// The map says which surface lies where; its unevenness is made here, at every size a pixel can show.
			auto* Ground = Node<UMaterialExpressionCustom>(Material, -100, 0);
			Ground->OutputType = CMOT_Float3;
			Ground->Inputs.Empty();
			FCustomInput& Plain = Ground->Inputs.AddDefaulted_GetRef();
			Plain.InputName = TEXT("Plain");
			Plain.Input.Connect(0, Albedo);
			FCustomInput& Here = Ground->Inputs.AddDefaulted_GetRef();
			Here.InputName = TEXT("Here");
			Here.Input.Connect(0, Node<UMaterialExpressionWorldPosition>(Material, -400, 100));
			Ground->Code = TEXT("float2 metres=Here.xy*0.01;\n") + UnevenCode(TEXT("float3(1.6,7.0,31.0)"), TEXT("float3(0.40,0.30,0.24)"))
				+ TEXT("float green=saturate((Plain.g-max(Plain.r,Plain.b))/max(Plain.g,1e-3)*5); return Plain*(1+uneven*lerp(0.5,1.0,green))*lerp(float3(1,1,1),float3(1.05,1.0,0.9),green*saturate(0.5+uneven*1.5));");
			UMaterialEditingLibrary::ConnectMaterialProperty(Ground, TEXT(""), MP_BaseColor);
		}
		UMaterialExpressionConstant* Matt = Node<UMaterialExpressionConstant>(Material, -300, 300);
		Matt->R = 0.05f;
		UMaterialEditingLibrary::ConnectMaterialProperty(Matt, TEXT(""), MP_Specular);
		UMaterialExpressionConstant* Roughness = Node<UMaterialExpressionConstant>(Material, -300, 200);
		Roughness->R = 0.9f;
		UMaterialEditingLibrary::ConnectMaterialProperty(Roughness, TEXT(""), MP_Roughness);
		UMaterialEditingLibrary::RecompileMaterial(Material);
		return Material;
	}

	/**
	 * Flat ground from under the outermost surface to the horizon, in that surface's average colour. Without it
	 * the sky's empty lower half shows as a blue band past the surface's edge from any height. It only closes the band
	 * without distance fog, which would turn everything past a couple of kilometres, the plane included, dark.
	 */
	void AddHorizon(UWorld* World, const FSurface& Outer, const TArray64<uint8>& HeightBytes, const TArray64<uint8>& ColourBytes, float AlbedoScale, TArray<UPackage*>& Packages, double BelowCm)
	{
		const uint16* Heights = reinterpret_cast<const uint16*>(HeightBytes.GetData());
		uint16 Lowest = MAX_uint16;
		for (int64 Index = 0; Index < HeightBytes.Num() / 2; ++Index)
		{
			Lowest = FMath::Min(Lowest, Heights[Index]);
		}
		FVector Sum = FVector::ZeroVector;
		const int64 Pixels = ColourBytes.Num() / 4;
		for (int64 Pixel = 0; Pixel < Pixels; ++Pixel)
		{
			Sum += FVector(FLinearColor(FColor(ColourBytes[Pixel * 4 + 2], ColourBytes[Pixel * 4 + 1], ColourBytes[Pixel * 4])));
		}
		UMaterial* Material = NewAsset<UMaterial>(TEXT("M_Horizon"), Packages);
		UMaterialExpressionConstant3Vector* Colour = Node<UMaterialExpressionConstant3Vector>(Material, -300, 0);
		Colour->Constant = FLinearColor(Sum / Pixels * AlbedoScale);
		UMaterialEditingLibrary::ConnectMaterialProperty(Colour, TEXT(""), MP_BaseColor);
		UMaterialExpressionConstant* Roughness = Node<UMaterialExpressionConstant>(Material, -300, 200);
		Roughness->R = 0.9f;
		UMaterialEditingLibrary::ConnectMaterialProperty(Roughness, TEXT(""), MP_Roughness);
		UMaterialEditingLibrary::RecompileMaterial(Material);

		const double Z = FMath::Min(Outer.LocationCm.Z + (double(Lowest) - 32768.0) * Outer.Scale.Z / 128.0, BelowCm) - HorizonSinkCm;
		AStaticMeshActor* Horizon = World->SpawnActor<AStaticMeshActor>(FVector(0, 0, Z), FRotator::ZeroRotator);
		Horizon->SetActorLabel(TEXT("EnvGenHorizon"));
		UStaticMeshComponent* Mesh = Horizon->GetStaticMeshComponent();
		// The engine's plane is 100 cm on a side.
		Mesh->SetStaticMesh(LoadObject<UStaticMesh>(nullptr, TEXT("/Engine/BasicShapes/Plane.Plane")));
		Mesh->SetMaterial(0, Material);
		Mesh->SetWorldScale3D(FVector(HorizonSizeCm / 100, HorizonSizeCm / 100, 1));
		// It is only there to be seen: nothing stands on it, and it takes no part in shadows or bounce light.
		Mesh->SetCollisionEnabled(ECollisionEnabled::NoCollision);
		Mesh->SetCastShadow(false);
		Mesh->bAffectDynamicIndirectLighting = false;
		Mesh->bAffectDistanceFieldLighting = false;
	}

	/** The inventory the pipeline wrote: a table with named columns. */
	bool LoadTrees(const FString& Path, TArray<FTree>& Out, TArray<FTree>& Understory, FString& Error)
	{
		FString Text;
		TSharedPtr<FJsonObject> Root;
		const TArray<TSharedPtr<FJsonValue>>* Columns = nullptr;
		const TArray<TSharedPtr<FJsonValue>>* Rows = nullptr;
		if (!FFileHelper::LoadFileToString(Text, *Path) || !FJsonSerializer::Deserialize(TJsonReaderFactory<>::Create(Text), Root) || !Root ||
			!Root->TryGetArrayField(TEXT("columns"), Columns) || !Root->TryGetArrayField(TEXT("trees"), Rows))
		{
			Error = FString::Printf(TEXT("cannot read the tree inventory %s"), *Path);
			return false;
		}
		TMap<FString, int32> Column;
		for (int32 Index = 0; Index < Columns->Num(); ++Index)
		{
			Column.Add((*Columns)[Index]->AsString(), Index);
		}
		for (const TCHAR* Needed : {TEXT("east_m"), TEXT("north_m"), TEXT("height_m"), TEXT("crown_radius_m"), TEXT("kind"), TEXT("trunk_diameter_m"), TEXT("crown_ratio"), TEXT("yaw_deg")})
		{
			if (!Column.Contains(Needed))
			{
				Error = FString::Printf(TEXT("the tree inventory has no column '%s'"), Needed);
				return false;
			}
		}
		for (const TSharedPtr<FJsonValue>& Value : *Rows)
		{
			const TArray<TSharedPtr<FJsonValue>>& Row = Value->AsArray();
			// A missing number (no species, so no trunk) reads as zero.
			const auto Number = [&](const TCHAR* Name) { double Read = 0; Row[Column[Name]]->TryGetNumber(Read); return Read; };
			FTree& Tree = Out.AddDefaulted_GetRef();
			Tree.EastM = Number(TEXT("east_m"));
			Tree.NorthM = Number(TEXT("north_m"));
			Tree.HeightM = Number(TEXT("height_m"));
			Tree.CrownRadiusM = Number(TEXT("crown_radius_m"));
			if (Column.Contains(TEXT("visual_crown_scale"))) Tree.VisualCrownScale = FMath::Clamp(Number(TEXT("visual_crown_scale")), 0.7, 1.0);
			Tree.TrunkDiameterM = Number(TEXT("trunk_diameter_m"));
			Tree.CrownRatio = Number(TEXT("crown_ratio"));
			Tree.YawDeg = Number(TEXT("yaw_deg"));
			Tree.Kind = FName(*Row[Column[TEXT("kind")]]->AsString());
		}
		const TArray<TSharedPtr<FJsonValue>>* Young = nullptr;
		if (Root->TryGetArrayField(TEXT("understory"), Young))
		{
			for (const TSharedPtr<FJsonValue>& Value : *Young)
			{
				const TArray<TSharedPtr<FJsonValue>>& Row = Value->AsArray();
				if (Row.Num() != 5)
				{
					Error = TEXT("an understory plant is not five numbers");
					return false;
				}
				FTree& Plant = Understory.AddDefaulted_GetRef();
				Plant.EastM = Row[0]->AsNumber();
				Plant.NorthM = Row[1]->AsNumber();
				Plant.HeightM = Row[2]->AsNumber();
				Plant.CrownRadiusM = Row[3]->AsNumber();
				Plant.YawDeg = Row[4]->AsNumber();
				Plant.Kind = TEXT("broadleaf");
			}
		}
		return true;
	}

	/** The meshes materials.json names for each kind of tree. They ship with an engine plugin; nothing is imported. */
	bool LoadTreeMeshes(const FString& Directory, TArray<FTreeMesh>& Out, FString& Error)
	{
		FString Text;
		TSharedPtr<FJsonObject> Root;
		const TSharedPtr<FJsonObject>* Trees = nullptr;
		const TSharedPtr<FJsonObject>* Kinds = nullptr;
		if (!FFileHelper::LoadFileToString(Text, *(Directory / TEXT("materials.json"))) || !FJsonSerializer::Deserialize(TJsonReaderFactory<>::Create(Text), Root) || !Root ||
			!Root->TryGetObjectField(TEXT("trees"), Trees) || !(*Trees)->TryGetObjectField(TEXT("kinds"), Kinds))
		{
			Error = TEXT("materials.json has no trees.kinds; run fetch-materials.ps1 again");
			return false;
		}
		for (const auto& Kind : (*Kinds)->Values)
		{
			for (const TSharedPtr<FJsonValue>& Path : Kind.Value->AsArray())
			{
				FTreeMesh& Mesh = Out.AddDefaulted_GetRef();
				Mesh.Kind = FName(*Kind.Key);
				Mesh.Asset = LoadObject<USkinnedAsset>(nullptr, *Path->AsString());
				if (!Mesh.Asset)
				{
					Error = FString::Printf(TEXT("cannot load the tree mesh %s; is the plugin it ships in enabled?"), *Path->AsString());
					return false;
				}
				const FBoxSphereBounds Bounds = Mesh.Asset->GetBounds();
				Mesh.HeightCm = 2 * Bounds.BoxExtent.Z;
				Mesh.RadiusCm = (Bounds.BoxExtent.X + Bounds.BoxExtent.Y) / 2;
				if (Mesh.HeightCm <= 0 || Mesh.RadiusCm <= 0)
				{
					Error = FString::Printf(TEXT("tree mesh %s has empty bounds"), *Path->AsString());
					return false;
				}
			}
		}
		return true;
	}

	/** The height of the imported surface at a point, in world centimetres, between its four vertices. */
	double SurfaceZ(const FSurface& Surface, const TArray64<uint8>& HeightBytes, double NorthCm, double EastCm)
	{
		const uint16* Heights = reinterpret_cast<const uint16*>(HeightBytes.GetData());
		const int32 Last = Surface.Vertices - 1;
		const double North = FMath::Clamp((NorthCm - Surface.LocationCm.X) / Surface.Scale.X, 0.0, double(Last));
		const double East = FMath::Clamp((EastCm - Surface.LocationCm.Y) / Surface.Scale.Y, 0.0, double(Last));
		const int32 N0 = FMath::Min(int32(North), Last - 1), E0 = FMath::Min(int32(East), Last - 1);
		const auto At = [&](int32 E, int32 N) { return double(Heights[E * Surface.Vertices + N]); };
		const double Low = FMath::Lerp(At(E0, N0), At(E0, N0 + 1), North - N0);
		const double High = FMath::Lerp(At(E0 + 1, N0), At(E0 + 1, N0 + 1), North - N0);
		return Surface.LocationCm.Z + (FMath::Lerp(Low, High, East - E0) - 32768.0) * Surface.Scale.Z / 128.0;
	}

	/**
	 * Stand every tree of the inventory on the surface, at its measured height and crown width. Each takes the mesh
	 * of its kind selected among similarly sized meshes. The meshes are instanced, cast shadows, and carry the tree
	 * stencil. Collision is separate and unseen: a cylinder for the trunk and one bounding the crown, sized from
	 * the species' inventory records. Distant trees, beyond the tile, are scenery: no shadows and no collision.
	 */
	AActor* AddTrees(UWorld* World, const FManifest& Manifest, const TArray64<uint8>& HeightBytes, const TArray<FTree>& Trees, TArray<FTreeMesh>& Meshes, int32& Placed, bool bDistant = false)
	{
		AActor* Actor = World->SpawnActor<AActor>();
		Actor->SetActorLabel(bDistant ? TEXT("EnvGenContextTrees") : TEXT("EnvGenTrees"));
		Actor->Tags.Add(EnvGenStandingTag());
		USceneComponent* Root = NewObject<USceneComponent>(Actor, TEXT("Root"));
		Root->SetMobility(EComponentMobility::Static);
		Actor->SetRootComponent(Root);
		Actor->AddInstanceComponent(Root);
		Root->RegisterComponent();
		const int32 Stencil = int32(Manifest.StencilClasses->GetNumberField(TEXT("tree")));
		for (int32 Index = 0; Index < Meshes.Num(); ++Index)
		{
			FTreeMesh& Mesh = Meshes[Index];
			Mesh.Instances = NewObject<UInstancedSkinnedMeshComponent>(Actor, *FString::Printf(TEXT("Trees_%s_%d"), *Mesh.Kind.ToString(), Index));
			Mesh.Instances->SetupAttachment(Root);
			Mesh.Instances->SetSkinnedAsset(Mesh.Asset);
			Mesh.Instances->SetMobility(EComponentMobility::Static);
			Mesh.Instances->PrimaryComponentTick.bCanEverTick = false;
			// Provider-free assemblies keep their reference pose at every distance.
			Mesh.Instances->SetAnimationMinScreenSize(1e10f);
			Mesh.Instances->SetCollisionEnabled(ECollisionEnabled::NoCollision);
			Mesh.Instances->SetRenderCustomDepth(true);
			Mesh.Instances->SetCustomDepthStencilValue(Stencil);
			Mesh.Instances->SetCastShadow(!bDistant);
			Actor->AddInstanceComponent(Mesh.Instances);
			Mesh.Instances->RegisterComponent();
			if (Mesh.Kind == FName(TEXT("broadleaf")))
			{
				// Broadleaves follow the year; conifers keep their needles.
				const TArray<FSkeletalMaterial>& Slots = Mesh.Asset->GetMaterials();
				for (int32 Slot = 0; Slot < Slots.Num(); ++Slot)
				{
					if (Slots[Slot].MaterialInterface && Slots[Slot].MaterialInterface->GetName().Contains(TEXT("Foliage")))
					{
						Mesh.Instances->SetMaterial(Slot, EnvGenSeasonalLeaf(Slots[Slot].MaterialInterface));
					}
				}
			}
		}
		// The engine's cylinder is 100 cm across and 100 cm tall, centred on its origin.
		UInstancedStaticMeshComponent* Solid = NewObject<UInstancedStaticMeshComponent>(Actor, TEXT("TreeCollision"));
		Solid->SetupAttachment(Root);
		Solid->SetStaticMesh(LoadObject<UStaticMesh>(nullptr, TEXT("/Engine/BasicShapes/Cylinder.Cylinder")));
		Solid->SetMobility(EComponentMobility::Static);
		Solid->SetCollisionProfileName(TEXT("BlockAll"));
		Solid->SetVisibility(false);
		Solid->SetHiddenInGame(true);
		Solid->SetCastShadow(false);
		Actor->AddInstanceComponent(Solid);
		Solid->RegisterComponent();

		Placed = 0;
		for (const FTree& Tree : Trees)
		{
			double BestStretch = TNumericLimits<double>::Max();
			for (FTreeMesh& Mesh : Meshes)
			{
				if (Mesh.Kind == Tree.Kind)
				{
					BestStretch = FMath::Min(BestStretch, FMath::Abs(FMath::Loge(Tree.HeightM * 100 / Mesh.HeightCm)));
				}
			}
			TArray<FTreeMesh*> Candidates;
			for (FTreeMesh& Mesh : Meshes)
			{
				if (Mesh.Kind == Tree.Kind && FMath::Abs(FMath::Loge(Tree.HeightM * 100 / Mesh.HeightCm)) <= BestStretch + FMath::Loge(1.25))
				{
					Candidates.Add(&Mesh);
				}
			}
			if (Candidates.IsEmpty())
			{
				continue;
			}
			FRandomStream Choice(FMath::FloorToInt(Tree.YawDeg * 1000000));
			FTreeMesh* Best = Candidates[Choice.RandRange(0, Candidates.Num() - 1)];
			const FVector Foot(Tree.NorthM * 100, Tree.EastM * 100, Tree.FootCm.IsSet() ? Tree.FootCm.GetValue() : SurfaceZ(Manifest.Tile, HeightBytes, Tree.NorthM * 100, Tree.EastM * 100));
			const double Wide = Tree.CrownRadiusM * 100 / Best->RadiusCm, Tall = Tree.HeightM * 100 / Best->HeightCm;
			const FBoxSphereBounds Bounds = Best->Asset->GetBounds();
			const FVector Origin = Foot - FVector(0, 0, (Bounds.Origin.Z - Bounds.BoxExtent.Z) * Tall);
			// Opposing axis changes preserve the measured crown's area, with modest silhouette variation.
			const double Aspect = Choice.FRandRange(0.9f, 1.1f);
			Best->Instances->AddInstance(FTransform(FRotator(0, Tree.YawDeg, 0), Origin, FVector(Wide * Aspect * Tree.VisualCrownScale, Wide / Aspect * Tree.VisualCrownScale, Tall)), 0, true);
			++Placed;
			if (Tree.TrunkDiameterM > 0 && Tree.CrownRatio > 0)
			{
				// A crown is only solid above a person's head: nobody meets an invisible wall under a small tree.
				constexpr double HeadroomCm = 230;
				const double HeightCm = Tree.HeightM * 100, CrownCm = FMath::Clamp(HeightCm - HeadroomCm, HeightCm * 0.1, HeightCm * Tree.CrownRatio);
				Solid->AddInstance(FTransform(FRotator::ZeroRotator, Foot + FVector(0, 0, (HeightCm - CrownCm) / 2), FVector(Tree.TrunkDiameterM, Tree.TrunkDiameterM, (HeightCm - CrownCm) / 100)), true);
				Solid->AddInstance(FTransform(FRotator::ZeroRotator, Foot + FVector(0, 0, HeightCm - CrownCm / 2), FVector(Tree.CrownRadiusM * 2, Tree.CrownRadiusM * 2, CrownCm / 100)), true);
			}
		}
		return Actor;
	}

	/**
	 * Trace down onto trees spread through the inventory, against their collision alone. Returns how far the worst
	 * hit is from the tree's measured top, and counts the trees a trace passed through.
	 */
	double WorstTreeTopErrorCm(AActor* Trees, const FManifest& Manifest, const TArray64<uint8>& HeightBytes, const TArray<FTree>& Inventory, int32& Checked, int32& Missed)
	{
		UInstancedStaticMeshComponent* Solid = Trees->FindComponentByClass<UInstancedStaticMeshComponent>();
		double Worst = 0;
		Checked = Missed = 0;
		const int32 Step = FMath::Max(Inventory.Num() / TreeChecks, 1);
		for (int32 Index = 0; Index < Inventory.Num(); Index += Step)
		{
			const FTree& Tree = Inventory[Index];
			if (Tree.TrunkDiameterM <= 0 || Tree.CrownRatio <= 0)
			{
				continue;
			}
			++Checked;
			const FVector Foot(Tree.NorthM * 100, Tree.EastM * 100, SurfaceZ(Manifest.Tile, HeightBytes, Tree.NorthM * 100, Tree.EastM * 100));
			FHitResult Hit;
			// A taller neighbour's crown may reach over this tree's top, so the hit may be higher, never lower.
			if (!Solid || !Solid->LineTraceComponent(Hit, Foot + FVector(0, 0, 200000), Foot, FCollisionQueryParams()))
			{
				++Missed;
				continue;
			}
			Worst = FMath::Max(Worst, Foot.Z + Tree.HeightM * 100 - Hit.Location.Z);
		}
		return Worst;
	}

	/** The building inventory the pipeline wrote. */
	bool LoadBuildings(const FString& Path, TArray<FBuilding>& Out, FString& Error)
	{
		FString Text;
		TSharedPtr<FJsonObject> Root;
		const TArray<TSharedPtr<FJsonValue>>* Rows = nullptr;
		if (!FFileHelper::LoadFileToString(Text, *Path) || !FJsonSerializer::Deserialize(TJsonReaderFactory<>::Create(Text), Root) || !Root || !Root->TryGetArrayField(TEXT("buildings"), Rows))
		{
			Error = FString::Printf(TEXT("cannot read the building inventory %s"), *Path);
			return false;
		}
		for (const TSharedPtr<FJsonValue>& Value : *Rows)
		{
			const TSharedPtr<FJsonObject> Item = Value->AsObject();
			FBuilding& Building = Out.AddDefaulted_GetRef();
			Building.EastM = Item->GetNumberField(TEXT("east_m"));
			Building.NorthM = Item->GetNumberField(TEXT("north_m"));
			Building.HeightM = Item->GetNumberField(TEXT("height_m"));
			Building.Architecture.Read(Item);
			Building.RoofCheckPoint = Building.Architecture.RoofCheckPoint(FVector2D(Building.EastM, Building.NorthM));
			const TArray<TSharedPtr<FJsonValue>>& Albedo = Item->GetArrayField(TEXT("roof_albedo"));
			Building.RoofAlbedo = FLinearColor(float(Albedo[0]->AsNumber()), float(Albedo[1]->AsNumber()), float(Albedo[2]->AsNumber()));
			for (const TSharedPtr<FJsonValue>& RingValue : Item->GetArrayField(TEXT("rings")))
			{
				TArray<FVector2D>& Ring = Building.Rings.AddDefaulted_GetRef();
				for (const TSharedPtr<FJsonValue>& Point : RingValue->AsArray())
				{
					Ring.Add(FVector2D(Point->AsArray()[0]->AsNumber(), Point->AsArray()[1]->AsNumber()));
				}
			}
			for (const TSharedPtr<FJsonValue>& Triangle : Item->GetArrayField(TEXT("roof_triangles")))
			{
				const TArray<TSharedPtr<FJsonValue>>& Corners = Triangle->AsArray();
				Building.RoofTriangles.Add(FIntVector(int32(Corners[0]->AsNumber()), int32(Corners[1]->AsNumber()), int32(Corners[2]->AsNumber())));
			}
		}
		return true;
	}

	UMaterial* MakeBuildingMaterial(float Roughness, TArray<UPackage*>& Packages)
	{
		return EnvGenArchitecture::MakeMaterial(EnvGenGeneratedPath(), Roughness, Packages);
	}

	/**
	 * Stand measured footprints on the surface and add the inventory's architectural kit.
	 * Geometry is merged per tile square for rendering and collision.
	 */
	TArray<AActor*> AddBuildings(UWorld* World, const FManifest& Manifest, const TArray64<uint8>& HeightBytes, TArray<FBuilding>& Buildings, UMaterial* Material, TArray<UPackage*>& Packages, int32& Placed)
	{
		constexpr double SquareM = 126;
		constexpr double SinkCm = 30;
		TMap<FIntPoint, TArray<int32>> Squares;
		for (int32 Index = 0; Index < Buildings.Num(); ++Index)
		{
			Squares.FindOrAdd(FIntPoint(FMath::FloorToInt(Buildings[Index].EastM / SquareM), FMath::FloorToInt(Buildings[Index].NorthM / SquareM))).Add(Index);
		}
		const int32 Stencil = int32(Manifest.StencilClasses->GetNumberField(TEXT("building")));
		const FLinearColor Wall(Manifest.WallAlbedo, Manifest.WallAlbedo, Manifest.WallAlbedo, EnvGenArchitecture::Plain);
		TArray<AActor*> Actors;
		Placed = 0;
		for (const TPair<FIntPoint, TArray<int32>>& Square : Squares)
		{
			UStaticMesh* Mesh = NewAsset<UStaticMesh>(FString::Printf(TEXT("SM_Buildings_%d_%d"), Square.Key.X, Square.Key.Y), Packages);
			FMeshDescription Description;
			FMeshDescription CollisionDescription;
			FStaticMeshAttributes(CollisionDescription).Register();
			FStaticMeshAttributes(CollisionDescription).GetVertexInstanceUVs().SetNumChannels(1);
			CollisionDescription.CreatePolygonGroup();
			bool bStructural = true;
			FVector TextureOrigin = FVector::ZeroVector, RoofU = FVector::ForwardVector, RoofV = FVector::RightVector;
			FStaticMeshAttributes Attributes(Description);
			Attributes.Register();
			TVertexAttributesRef<FVector3f> Positions = Attributes.GetVertexPositions();
			TVertexInstanceAttributesRef<FVector3f> Normals = Attributes.GetVertexInstanceNormals();
			TVertexInstanceAttributesRef<FVector2f> Uvs = Attributes.GetVertexInstanceUVs();
			Uvs.SetNumChannels(4);
			TPolygonGroupAttributesRef<FName> Slots = Attributes.GetPolygonGroupMaterialSlotNames();
			const FPolygonGroupID Group = Description.CreatePolygonGroup();
			Slots[Group] = FName(TEXT("Building"));
			// A mesh description's polygon faces the side its corners run counter-clockwise on, which here is the side
			// opposite (B - A) x (C - A) (the build's collision trace proves it). A triangle is turned to face its normal.
			const auto AddTriangle = [&](FVector A, FVector B, FVector C, const FVector& Normal, const FLinearColor& Colour)
			{
				if (FVector::CrossProduct(B - A, C - A).Dot(Normal) > 0)
				{
					Swap(B, C);
				}
				FVertexInstanceID Corners[3];
				const FVector* Points[3] = {&A, &B, &C};
				for (int32 Corner = 0; Corner < 3; ++Corner)
				{
					const FVertexID Vertex = Description.CreateVertex();
					Positions[Vertex] = FVector3f(*Points[Corner]);
					Corners[Corner] = Description.CreateVertexInstance(Vertex);
					Normals[Corners[Corner]] = FVector3f(Normal);
					Uvs.Set(Corners[Corner], 2, FVector2f(Colour.R, Colour.G));
					Uvs.Set(Corners[Corner], 3, FVector2f(Colour.B, Colour.A));
					const FVector P = (*Points[Corner]-TextureOrigin) * 0.01;
					const FVector Tangent = FVector::CrossProduct(FVector::UpVector, Normal).GetSafeNormal();
					Uvs.Set(Corners[Corner], 0, FMath::Abs(Normal.Z) > 0.5 ? FVector2f(P.Dot(RoofU), P.Dot(RoofV)) : FVector2f(P.Dot(Tangent), P.Z));
				}
				Description.CreatePolygon(Group, {Corners[0], Corners[1], Corners[2]});
				if (bStructural) { EnvGenArchitecture::AppendCollisionTriangle(CollisionDescription, A, B, C, Normal); }
			};
			for (const int32 Index : Square.Value)
			{
				FBuilding& Building = Buildings[Index];
				const FLinearColor Facade = Building.Architecture.bDetailed ? Building.Architecture.Wall : Wall;
				const double AnchorZ = SurfaceZ(Manifest.Tile, HeightBytes, Building.NorthM * 100, Building.EastM * 100);
				bStructural = true;
				TextureOrigin = FVector(Building.NorthM*100, Building.EastM*100, AnchorZ);
				RoofU = FVector(Building.Architecture.Along.Y, Building.Architecture.Along.X, 0);
				RoofV = FVector(Building.Architecture.Along.X, -Building.Architecture.Along.Y, 0);
				TArray<double> Ground;
				double RequiredRoofZ = AnchorZ;
				for (const TArray<FVector2D>& Ring : Building.Rings)
				{
					for (const FVector2D& Point : Ring)
					{
						Ground.Add(SurfaceZ(Manifest.Tile, HeightBytes, Point.Y * 100, Point.X * 100));
						const double Clearance = Building.Architecture.StandRows > 0 ? 0 : 50;
						RequiredRoofZ = FMath::Max(RequiredRoofZ, Ground.Last()+Clearance-Building.Architecture.RoofOffsetM(Point)*100);
					}
				}
				// On a slope the roof is a roof height over the anchor, but never under the ground at a corner.
				Building.TopCm = FMath::Max(AnchorZ + Building.HeightM * 100, RequiredRoofZ);
				Building.TerrainLiftCm = Building.TopCm-(AnchorZ + Building.HeightM * 100);
				int32 First = 0;
				const auto Corner = [&](const FVector2D& Point, double Z) { return FVector(Point.Y * 100, Point.X * 100, Z); };
				for (const TArray<FVector2D>& Ring : Building.Rings)
				{
					for (int32 Point = 0; Point < Ring.Num(); ++Point)
					{
						const FVector2D& From = Ring[Point];
						const FVector2D& To = Ring[(Point + 1) % Ring.Num()];
						Building.Architecture.AddWall(From, To, Ground[First+Point]-SinkCm, Ground[First+(Point+1)%Ring.Num()]-SinkCm, Building.TopCm, Facade, AddTriangle);
					}
					First += Ring.Num();
				}
				TArray<FVector2D> Points;
				for (const TArray<FVector2D>& Ring : Building.Rings)
				{
					Points.Append(Ring);
				}
				const FLinearColor Roof = Building.Architecture.RoofColour(Building.RoofAlbedo);
				if (!Building.Architecture.AddRoof(Building.TopCm, Roof, AddTriangle))
				{
					for (const FIntVector& Triangle : Building.RoofTriangles)
					{
						AddTriangle(Corner(Points[Triangle.X], Building.TopCm), Corner(Points[Triangle.Y], Building.TopCm), Corner(Points[Triangle.Z], Building.TopCm), FVector::UpVector, Roof);
					}
				}
				bStructural = false;
				Building.Architecture.AddDetails(Building.Rings, Building.TopCm, Building.RoofCheckPoint,
					[&](double East, double North) { return SurfaceZ(Manifest.Tile, HeightBytes, North*100, East*100); }, AddTriangle);
				Building.TopCm += Building.Architecture.RoofOffsetM(Building.RoofCheckPoint)*100;
				++Placed;
			}
			Mesh->GetStaticMaterials().Add(FStaticMaterial(Material, FName(TEXT("Building"))));
			UStaticMesh::FBuildMeshDescriptionsParams Params;
			Params.bBuildSimpleCollision = false;
			Params.bFastBuild = false;
			Params.PerLODOverrides.AddDefaulted_GetRef().bUseFullPrecisionUVs = true;
			Mesh->GetNaniteSettings().bEnabled = true;
			Mesh->GetNaniteSettings().FallbackPercentTriangles = 1.0f;
			Mesh->GetNaniteSettings().FallbackRelativeError = 0.0f;
			Mesh->BuildFromMeshDescriptions({&Description}, Params);
			FStaticMeshCompilingManager::Get().FinishCompilation({Mesh});
			AStaticMeshActor* Actor = World->SpawnActor<AStaticMeshActor>(FVector::ZeroVector, FRotator::ZeroRotator);
			Actor->SetActorLabel(FString::Printf(TEXT("EnvGenBuildings_%d_%d"), Square.Key.X, Square.Key.Y));
			Actor->Tags.Add(EnvGenStandingTag());
			UStaticMeshComponent* Component = Actor->GetStaticMeshComponent();
			Component->SetMobility(EComponentMobility::Static);
			Component->SetStaticMesh(Mesh);
			Component->SetCollisionProfileName(TEXT("NoCollision"));
			// Screen-space contact rays self-occlude the thin seating rows; normal mesh shadows remain enabled.
			Component->SetCastContactShadow(false);
			Component->SetRenderCustomDepth(true);
			Component->SetCustomDepthStencilValue(Stencil);
			EnvGenArchitecture::AttachCollision(Actor, CollisionDescription, EnvGenGeneratedPath(), FString::Printf(TEXT("SM_BuildingCollision_%d_%d"), Square.Key.X, Square.Key.Y), Packages);
			Actors.Add(Actor);
		}
		return Actors;
	}

	/**
	 * Trace down onto buildings spread through the inventory, and return how far the worst hit is from the roof the
	 * build placed, counting the traces that found no building. Trees are ignored: a crown may overhang a roof.
	 */
	double WorstBuildingTopErrorCm(UWorld* World, const FManifest& Manifest, const TArray<FBuilding>& Inventory, const AActor* Trees, const TArray<AActor*>& Streetscape, int32& Checked, int32& Missed, int32* Off = nullptr)
	{
		double Worst = 0;
		Checked = Missed = 0;
		FCollisionQueryParams Params;
		Params.AddIgnoredActors(Streetscape);
		if (Trees)
		{
			Params.AddIgnoredActor(Trees);
		}
		for (int32 Index = 0; Index < Inventory.Num(); ++Index)
		{
			const FBuilding& Building = Inventory[Index];
			++Checked;
			const FVector At(Building.RoofCheckPoint.Y * 100, Building.RoofCheckPoint.X * 100, 0);
			FHitResult Hit;
			if (!World->LineTraceSingleByChannel(Hit, At + FVector(0, 0, 200000), At - FVector(0, 0, 200000), ECC_WorldStatic, Params) || !Hit.GetActor() || !Hit.GetActor()->ActorHasTag(EnvGenStandingTag()))
			{
				++Missed;
				continue;
			}
			const double Error = FMath::Abs(Hit.Location.Z - Building.TopCm);
			if (Error > SurfaceToleranceCm)
			{
				UE_LOG(LogEnvGen, Warning, TEXT("building %d roof collision error %.3f cm"), Index, Error);
				if (Off) { ++*Off; }
			}
			Worst = FMath::Max(Worst, Error);
		}
		return Worst;
	}

	void AddSiteInfo(UWorld* World, const FManifest& Manifest)
	{
		AEnvGenSiteInfo* Site = World->SpawnActor<AEnvGenSiteInfo>();
		Site->SetActorLabel(TEXT("EnvGenSiteInfo"));
		const FJsonObject& Geo = *Manifest.Georeference;
		Site->ProjectedCrs = Geo.GetStringField(TEXT("crs"));
		Site->OriginEastingM = Geo.GetNumberField(TEXT("origin_easting_m"));
		Site->OriginNorthingM = Geo.GetNumberField(TEXT("origin_northing_m"));
		Site->OriginLatitudeDeg = Geo.GetNumberField(TEXT("origin_latitude_deg"));
		Site->OriginLongitudeDeg = Geo.GetNumberField(TEXT("origin_longitude_deg"));
		Site->OriginHeightM = Geo.GetNumberField(TEXT("origin_height_m"));
		Site->VerticalDatum = Geo.GetStringField(TEXT("vertical_datum"));
		Site->TrueNorthFromGridNorthDeg = Geo.GetNumberField(TEXT("true_north_from_grid_north_deg"));
		Site->TileSizeCm = Manifest.TileSizeCm;
		for (const auto& Class : Manifest.StencilClasses->Values)
		{
			Site->StencilClasses.Add(FName(*Class.Key), int32(Class.Value->AsNumber()));
		}
		// The actor that changes the light and weather while the map runs starts at the conditions built here.
		AEnvGenEnvironment* Environment = World->SpawnActor<AEnvGenEnvironment>();
		Environment->SetActorLabel(TEXT("EnvGenEnvironment"));
		Environment->LatitudeDeg = Site->OriginLatitudeDeg;
		Environment->TrueNorthFromGridNorthDeg = Site->TrueNorthFromGridNorthDeg;
		Environment->Conditions.DayOfYear = Manifest.Lighting.DayOfYear;
		Environment->Conditions.SolarTimeHours = float(Manifest.Lighting.SolarTimeHours);
		Environment->Parameters = EnvGenConditionsCollection();
	Environment->Tracks->Parameters = Environment->Parameters;
	Environment->Tracks->Target = EnvGenTracksMap();
		EnvGenAddPrecipitation(World);
	}

	/**
	 * Trace the collision surface at vertices spread unevenly over the tile and compare with the heights
	 * that were imported. A transposed or mirrored import fails this; so does missing collision.
	 */
	double WorstSurfaceErrorCm(UWorld* World, const FManifest& Manifest, const TArray64<uint8>& HeightBytes, const TArray<const AActor*>& Above, int32& Missed)
	{
		const uint16* Heights = reinterpret_cast<const uint16*>(HeightBytes.GetData());
		const int32 Last = Manifest.Tile.Vertices - 1;
		double Worst = 0;
		Missed = 0;
		// What stands on the ground is not the ground.
		FCollisionQueryParams Params;
		for (const AActor* Standing : Above)
		{
			if (Standing)
			{
				Params.AddIgnoredActor(Standing);
			}
		}
		for (const double* Fraction : CheckPoints)
		{
			const int32 NorthIndex = FMath::RoundToInt32(Fraction[0] * Last);
			const int32 EastIndex = FMath::RoundToInt32(Fraction[1] * Last);
			const double Expected = Manifest.Tile.LocationCm.Z + (double(Heights[EastIndex * Manifest.Tile.Vertices + NorthIndex]) - 32768.0) * Manifest.Tile.Scale.Z / 128.0;
			const FVector At(Manifest.Tile.LocationCm.X + NorthIndex * Manifest.Tile.Scale.X, Manifest.Tile.LocationCm.Y + EastIndex * Manifest.Tile.Scale.Y, 0);
			FHitResult Hit;
			if (!World->LineTraceSingleByChannel(Hit, At + FVector(0, 0, 200000), At - FVector(0, 0, 200000), ECC_WorldStatic, Params))
			{
				++Missed;
				continue;
			}
			Worst = FMath::Max(Worst, FMath::Abs(Hit.Location.Z - Expected));
		}
		return Worst;
	}

	/**
	 * Read every layer's merged weight back at the manifest's check points and compare it with what the manifest
	 * says is there. Returns the largest difference out of 255, or 255 if a layer cannot be read. A dropped,
	 * swapped or transposed weightmap fails this; so does a layer attached to the wrong file.
	 */
	int32 WorstWeightError(ALandscape* Landscape, const FManifest& Manifest)
	{
		ULandscapeInfo* Info = Landscape->GetLandscapeInfo();
		int32 Worst = 0;
		FLandscapeEditDataInterface Edit(Info);
		for (const FCheckPoint& Point : Manifest.CheckPoints)
		{
			const int32 Last = Manifest.Tile.Vertices - 1;
			if (Last < 1 || Point.North < 0 || Point.East < 0 || Point.North > Last || Point.East > Last) return 255;
			for (const FLayer& Layer : Manifest.Layers)
			{
				ULandscapeLayerInfoObject* Merged = Info->GetLayerInfoByName(Layer.Name);
				const int32* Expected = Point.Weights.Find(Layer.Name);
				if (!Merged || !Expected)
				{
					return 255;
				}
				// At the positive landscape edge a singleton query selects the next (absent) component.
				const int32 X1 = FMath::Min(Point.North, Last - 1), Y1 = FMath::Min(Point.East, Last - 1);
				uint8 Weights[4] = {};
				Edit.GetWeightDataFast(Merged, X1, Y1, Point.North, Point.East, Weights, 2);
				const uint8 Weight = Weights[(Point.East - Y1) * 2 + Point.North - X1];
				Worst = FMath::Max(Worst, FMath::Abs(int32(Weight) - *Expected));
			}
		}
		return Worst;
	}
}

struct FEnvGenLevelBuild::FState
{
	FManifest Manifest;
	FString MapPath;
	TArray64<uint8> HeightBytes;
	TArray<UPackage*> Packages;
	UWorld* World = nullptr;
	ALandscape* Landscape = nullptr;
	ALandscape* Surround = nullptr;
	FEnvGenDrylandCount Dryland;
	FEnvGenContextState ContextGeometry;
	TArray<FTree> Trees;
	AActor* TreeActor = nullptr;
	int32 TreesPlaced = 0;
	TArray<FBuilding> Buildings;
	TArray<AActor*> BuildingActors;
	int32 BuildingsPlaced = 0;
	int32 MaterialErrors = 0;
	TArray<AActor*> StreetscapeActors;
	TSharedRef<FJsonObject> StreetscapeReceipt = MakeShared<FJsonObject>();
	float Waited = 0;
	int32 Frames = 0;
};

bool FEnvGenLevelBuild::Start(const FString& ManifestPath, const FString& MapPath, const FString& MaterialsDirectory)
{
	State = MakeShared<FState>();
	State->MapPath = MapPath.IsEmpty() ? FString(DefaultMapPath) : MapPath;
	// The target map is deleted and rewritten, so it may only be one of ours.
	if (!State->MapPath.StartsWith(OwnedPath))
	{
		UE_LOG(LogEnvGen, Error, TEXT("the map must be under %s, got %s"), OwnedPath, *State->MapPath);
		return false;
	}
	FManifest& Manifest = State->Manifest;
	FString Error;
	if (!LoadManifest(ManifestPath, Manifest, Error))
	{
		UE_LOG(LogEnvGen, Error, TEXT("%s"), *Error);
		return false;
	}

	for (const TCHAR* Name : {TEXT("rubble"), TEXT("cement"), TEXT("stones"), TEXT("leaves")}) Manifest.Rubble.AddDefaulted_GetRef().Name = Name;
	if (!Manifest.WashesFile.IsEmpty()) Manifest.Rubble.AddDefaulted_GetRef().Name = TEXT("wash");
	// A road through a wood is paved though none of the ground is: its mesh still wants the asphalt scan.
	if (!Manifest.Layers.ContainsByPredicate([](const FLayer& Layer) { return Layer.Name == PavedLayer; }))
	{
		Manifest.Rubble.AddDefaulted_GetRef().Name = PavedLayer;
	}
	if (!LoadScans(MaterialsDirectory, Manifest.Layers, Error) || !LoadScans(MaterialsDirectory, Manifest.Rubble, Error))
	{
		UE_LOG(LogEnvGen, Error, TEXT("%s"), *Error);
		return false;
	}
	TArray<FTreeMesh> TreeMeshes;
	TArray<FTree> Understory;
	if (!Manifest.BuildingsFile.IsEmpty() && !LoadBuildings(Manifest.Directory / Manifest.BuildingsFile, State->Buildings, Error))
	{
		UE_LOG(LogEnvGen, Error, TEXT("%s"), *Error);
		return false;
	}
	if (!Manifest.TreesFile.IsEmpty() && (!LoadTrees(Manifest.Directory / Manifest.TreesFile, State->Trees, Understory, Error) || !LoadTreeMeshes(MaterialsDirectory, TreeMeshes, Error)))
	{
		UE_LOG(LogEnvGen, Error, TEXT("%s"), *Error);
		return false;
	}
	for (FLayer& Layer : Manifest.Layers)
	{
		int32 Width = 0, Height = 0;
		if (!DecodePng(Manifest.Directory / Layer.File, ERGBFormat::Gray, 8, Layer.Weights, Width, Height) || Width != Manifest.Tile.Vertices || Height != Manifest.Tile.Vertices)
		{
			UE_LOG(LogEnvGen, Error, TEXT("%s is not a %dx%d 8-bit grey PNG"), *Layer.File, Manifest.Tile.Vertices, Manifest.Tile.Vertices);
			return false;
		}
	}
	TArray64<uint8> MacroBytes, SurroundHeightBytes, SurroundColourBytes;
	FIntPoint MacroSize(0, 0), SurroundColourSize(0, 0);
	if (!DecodeSurface(Manifest, Manifest.Tile, State->HeightBytes, MacroBytes, MacroSize))
	{
		return false;
	}
	if (Manifest.Surround && !DecodeSurface(Manifest, *Manifest.Surround, SurroundHeightBytes, SurroundColourBytes, SurroundColourSize))
	{
		return false;
	}
	TArray64<uint8> GeometryColourBytes;
	int32 GeometryWidth = 0, GeometryHeight = 0;
	if (!Manifest.GeometryColourFile.IsEmpty() && (Manifest.GeometryColourFile != TEXT("context_geometry_colour.png")
		|| !DecodePng(Manifest.Directory / Manifest.GeometryColourFile, ERGBFormat::BGRA, 8, GeometryColourBytes, GeometryWidth, GeometryHeight)
		|| GeometryWidth != SurroundColourSize.X || GeometryHeight != SurroundColourSize.Y))
	{
		UE_LOG(LogEnvGen, Error, TEXT("invalid context geometry colour image"));
		return false;
	}

	const auto StreetscapeHeight = [&](double North, double East) {
		return EnvGenStreetscapeHeight(State->HeightBytes, Manifest.Tile.Vertices,
			Manifest.Tile.LocationCm, Manifest.Tile.Scale, North, East);
	};
	TArray64<uint8> StreetscapeMaskBytes;
	int32 StreetscapeMaskWidth = 0, StreetscapeMaskHeight = 0;
	if ((!Manifest.StreetscapeMaskFile.IsEmpty() && !DecodePng(Manifest.Directory / Manifest.StreetscapeMaskFile,
		ERGBFormat::Gray, 8, StreetscapeMaskBytes, StreetscapeMaskWidth, StreetscapeMaskHeight))
		|| !ValidateEnvGenStreetscape(ManifestPath, StreetscapeHeight, Error))
	{
		UE_LOG(LogEnvGen, Error, TEXT("streetscape preflight failed: %s"), Error.IsEmpty() ? TEXT("cannot decode grass mask") : *Error);
		return false;
	}

	const bool bCalibratedTurf = !Manifest.Turf.FieldGreen.IsEmpty();
	TMap<FString, TArray64<uint8>> VerifiedControlPixels;
	if (bCalibratedTurf)
	{
		for (const FString& Name : {Manifest.Turf.GrowthFile, Manifest.Turf.ConditionFile, Manifest.Turf.ColourConditionFile, Manifest.Turf.NearConditionFile})
		{
			TArray64<uint8> Compressed, Pixels;
			int32 Width = 0, Height = 0;
			if (!FFileHelper::LoadFileToArray(Compressed, *(Manifest.Directory / Name)) ||
				!FSHA1::HashBuffer(Compressed.GetData(), Compressed.Num()).ToString().Equals(Manifest.Turf.ControlSha1[Name], ESearchCase::IgnoreCase) ||
				((Name == Manifest.Turf.ColourConditionFile || Name == Manifest.Turf.NearConditionFile) &&
					(Compressed.Num() < 26 || Compressed[24] != 8 || Compressed[25] != 2)) ||
				!DecodeImageBytes(Compressed, ERGBFormat::BGRA, 8, Pixels, Width, Height, EImageFormat::PNG) ||
				Width != Manifest.Turf.ControlPixels || Height != Manifest.Turf.ControlPixels)
			{
				UE_LOG(LogEnvGen, Error, TEXT("invalid turf control %s; rebuild the pipeline"), *Name);
				return false;
			}
			if (Name == Manifest.Turf.ColourConditionFile || Name == Manifest.Turf.NearConditionFile)
			{
				for (int64 Index = 0; Index < Pixels.Num(); Index += 4)
					if (Pixels[Index] != 0)
					{
						UE_LOG(LogEnvGen, Error, TEXT("invalid turf reserved channel in %s; rebuild the pipeline"), *Name);
						return false;
					}
			}
			VerifiedControlPixels.Add(Name, MoveTemp(Pixels));
		}
	}

	// From scratch: nothing generated by an earlier run survives. The editor starts on a blank map first,
	// so the old level and its assets are not loaded when their files go.
	State->World = UEditorLoadingAndSavingUtils::NewBlankMap(false);
	if (!State->World)
	{
		UE_LOG(LogEnvGen, Error, TEXT("could not create a blank map"));
		return false;
	}
	FString GeneratedDirectory, MapFile;
	if (!FPackageName::TryConvertLongPackageNameToFilename(EnvGenGeneratedPath(), GeneratedDirectory) ||
		!FPackageName::TryConvertLongPackageNameToFilename(State->MapPath, MapFile, FPackageName::GetMapPackageExtension()))
	{
		UE_LOG(LogEnvGen, Error, TEXT("cannot turn %s or %s into a file path"), *EnvGenGeneratedPath(), *State->MapPath);
		return false;
	}
	const FString ReceiptPath = FPaths::ProjectSavedDir() / TEXT("EnvGen/build_receipt.json");
	if (!IFileManager::Get().Delete(*ReceiptPath, false))
	{
		UE_LOG(LogEnvGen, Error, TEXT("cannot invalidate the previous build receipt"));
		return false;
	}
	IFileManager::Get().DeleteDirectory(*GeneratedDirectory, false, true);
	IFileManager::Get().Delete(*MapFile);

	UTexture2D* Macro = MakeTexture(TEXT("T_MacroColour"), MacroSize.X, MacroSize.Y, TSF_BGRA8, MacroBytes.GetData(), true, State->Packages);
	if (!Manifest.BasinsFile.IsEmpty())
	{
		TArray64<uint8> Bytes;
		int32 Width = 0, Height = 0;
		if (!DecodePng(Manifest.Directory / Manifest.BasinsFile, ERGBFormat::Gray, 8, Bytes, Width, Height))
		{
			UE_LOG(LogEnvGen, Error, TEXT("cannot decode %s"), *Manifest.BasinsFile);
			return false;
		}
		Manifest.Basins = MakeTexture(TEXT("T_Basins"), Width, Height, TSF_G8, Bytes.GetData(), false, State->Packages, TC_Grayscale);
		Manifest.Basins->NeverStream = true;
		Manifest.Basins->MipGenSettings = TMGS_NoMipmaps;
		Manifest.Basins->AddressX = Manifest.Basins->AddressY = TA_Clamp;
		Manifest.Basins->PostEditChange();
		EnvGenBasinFrame = FVector4d(Manifest.Tile.LocationCm.X, Manifest.Tile.LocationCm.Y, Width * Manifest.Tile.Scale.X, Manifest.BasinsFullCm);
	}
	if (!Manifest.WashesFile.IsEmpty())
	{
		TArray64<uint8> Bytes;
		int32 Width = 0, Height = 0;
		if (!DecodePng(Manifest.Directory / Manifest.WashesFile, ERGBFormat::Gray, 8, Bytes, Width, Height))
		{
			UE_LOG(LogEnvGen, Error, TEXT("cannot decode %s"), *Manifest.WashesFile);
			return false;
		}
		Manifest.Washes = MakeTexture(TEXT("T_Washes"), Width, Height, TSF_G8, Bytes.GetData(), false, State->Packages, TC_Grayscale);
		Manifest.Washes->NeverStream = true;
		Manifest.Washes->AddressX = Manifest.Washes->AddressY = TA_Clamp;
		Manifest.Washes->PostEditChange();
	}
	UTexture2D* StreetscapeMask = nullptr;
	if (!Manifest.StreetscapeMaskFile.IsEmpty())
	{
		StreetscapeMask = MakeTexture(TEXT("T_StreetscapeGrass"), StreetscapeMaskWidth, StreetscapeMaskHeight,
			TSF_G8, StreetscapeMaskBytes.GetData(), false, State->Packages, TC_Grayscale);
		// A streamed coarse mip can put every blade of an edge tuft on the wrong side.
		StreetscapeMask->NeverStream = true;
		StreetscapeMask->MipGenSettings = TMGS_NoMipmaps;
		StreetscapeMask->PostEditChange();
	}
	UTexture2D* Ratio = nullptr;
	if (!Manifest.RatioFile.IsEmpty())
	{
		TArray64<uint8> RatioBytes;
		int32 RatioWidth = 0, RatioHeight = 0;
		if (!DecodePng(Manifest.Directory / Manifest.RatioFile, ERGBFormat::BGRA, 8, RatioBytes, RatioWidth, RatioHeight))
		{
			UE_LOG(LogEnvGen, Error, TEXT("cannot decode %s"), *Manifest.RatioFile);
			return false;
		}
		// Uncompressed: block compression would put steps of about 5 % in a texture whose job is small ratios.
		Ratio = MakeTexture(TEXT("T_DetailRatio"), RatioWidth, RatioHeight, TSF_BGRA8, RatioBytes.GetData(), false, State->Packages, TC_VectorDisplacementmap);
	}
	UTexture2D* Grain = nullptr;
	if (!Manifest.GrainFile.IsEmpty())
	{
		TArray64<uint8> GrainBytes;
		int32 GrainWidth = 0, GrainHeight = 0;
		if (!DecodePng(Manifest.Directory / Manifest.GrainFile, ERGBFormat::Gray, 8, GrainBytes, GrainWidth, GrainHeight))
		{
			UE_LOG(LogEnvGen, Error, TEXT("cannot decode %s"), *Manifest.GrainFile);
			return false;
		}
		Grain = MakeTexture(TEXT("T_Grain"), GrainWidth, GrainHeight, TSF_G8, GrainBytes.GetData(), false, State->Packages, TC_Grayscale);
	}
	UTexture2D* Survey = nullptr;
	if (!Manifest.SurveyFile.IsEmpty())
	{
		TArray64<uint8> SurveyBytes;
		int32 SurveyWidth = 0, SurveyHeight = 0;
		const ERGBFormat Format = Manifest.bSurveyWeighted ? ERGBFormat::BGRA : ERGBFormat::Gray;
		if (!DecodePng(Manifest.Directory / Manifest.SurveyFile, Format, 8, SurveyBytes, SurveyWidth, SurveyHeight))
		{
			UE_LOG(LogEnvGen, Error, TEXT("cannot decode %s"), *Manifest.SurveyFile);
			return false;
		}
		// A virtual texture: at a centimetre a pixel the file is hundreds of megabytes, and only the pages in view are resident.
		const uint8 Neutral = uint8(Manifest.SurveyZero);
		// Virtual-texture padding carries the same neutral log and zero weight as missing source pixels.
		Survey = MakeTexture(TEXT("T_SurveyDetail"), SurveyWidth, SurveyHeight, Manifest.bSurveyWeighted ? TSF_BGRA8 : TSF_G8,
			SurveyBytes.GetData(), false, State->Packages, Manifest.bSurveyWeighted ? TC_VectorDisplacementmap : TC_Grayscale, true,
			Manifest.bSurveyWeighted ? FColor(Neutral, Neutral, Neutral, 0) : FColor::Black);
	}
	UTexture2D* OrthoMasks = nullptr;
	UTexture2D* OrthoColour = nullptr;
	UTexture2D* FallbackWeights = nullptr;
	if (!Manifest.OrthoMasksFile.IsEmpty())
	{
		TArray64<uint8> Bytes;
		int32 Width = 0, Height = 0;
		if (!DecodePng(Manifest.Directory / Manifest.OrthoMasksFile, ERGBFormat::BGRA, 8, Bytes, Width, Height))
		{
			UE_LOG(LogEnvGen, Error, TEXT("cannot decode %s"), *Manifest.OrthoMasksFile);
			return false;
		}
		OrthoMasks = MakeTexture(TEXT("T_OrthoMasks"), Width, Height, TSF_BGRA8, Bytes.GetData(), false, State->Packages, TC_VectorDisplacementmap, true);
		if (!DecodePng(Manifest.Directory / Manifest.OrthoColourFile, ERGBFormat::BGRA, 8, Bytes, Width, Height))
		{
			UE_LOG(LogEnvGen, Error, TEXT("cannot decode %s"), *Manifest.OrthoColourFile);
			return false;
		}
		OrthoColour = MakeTexture(TEXT("T_OrthoColour"), Width, Height, TSF_BGRA8, Bytes.GetData(), true, State->Packages);
		if (Manifest.FallbackWeightsFile.IsEmpty() || !DecodePng(Manifest.Directory / Manifest.FallbackWeightsFile, ERGBFormat::BGRA, 8, Bytes, Width, Height))
		{
			UE_LOG(LogEnvGen, Error, TEXT("native masks need original fallback weights: rebuild the pipeline"));
			return false;
		}
		FallbackWeights = MakeTexture(TEXT("T_SurfaceFallback"), Width, Height, TSF_BGRA8, Bytes.GetData(), false, State->Packages, TC_VectorDisplacementmap);
	}
	UTexture2D* RootBoundary = OrthoMasks && OrthoColour && !Manifest.bProcfillSurfaceOverride ? MakeRootBoundary(OrthoMasks, OrthoColour, State->Packages) : nullptr;
	UTexture2D* RootFallback = nullptr;
	if (Manifest.bProcfillSurfaceOverride)
	{
		const int32 Vertices = Manifest.Tile.Vertices;
		TArray64<FColor> Resolved;
		Resolved.Init(FColor(0, 0, 0, 255), int64(Vertices) * Vertices);
		for (const FLayer& Layer : Manifest.Layers)
			for (int64 Index = 0; Index < Resolved.Num(); ++Index)
			{
				if (Layer.Name == GrassLayer) Resolved[Index].R = Layer.Weights[Index];
				else if (Layer.Name == PavedLayer) Resolved[Index].G = Layer.Weights[Index];
				else if (Layer.Name == SoilLayer) Resolved[Index].B = Layer.Weights[Index];
			}
		RootFallback = MakeTexture(TEXT("T_TurfRootFallback"), Vertices, Vertices, TSF_BGRA8, reinterpret_cast<const uint8*>(Resolved.GetData()), false, State->Packages, TC_VectorDisplacementmap);
	}
	else if (FallbackWeights)
	{
		const uint8* Bytes = FallbackWeights->Source.LockMipReadOnly(0, 0, 0);
		RootFallback = MakeTexture(TEXT("T_TurfRootFallback"), int32(FallbackWeights->Source.GetSizeX()), int32(FallbackWeights->Source.GetSizeY()), TSF_BGRA8, Bytes, false, State->Packages, TC_VectorDisplacementmap);
		FallbackWeights->Source.UnlockMip(0, 0, 0);
	}
	if (RootFallback)
	{
		RootFallback->AddressX = TA_Clamp;
		RootFallback->AddressY = TA_Clamp;
		RootFallback->NeverStream = true;
		RootFallback->MipGenSettings = TMGS_NoMipmaps;
		RootFallback->PostEditChange();
	}
	UTexture2D* ProcfillDebug = nullptr;
	if (Manifest.bProcfillDebugView && !Manifest.ProcfillDebugFile.IsEmpty())
	{
		const FString& File = Manifest.ProcfillDebugFile;
		TArray64<uint8> Bytes;
		int32 Width = 0, Height = 0;
		if (!DecodePng(Manifest.Directory / File, ERGBFormat::BGRA, 8, Bytes, Width, Height))
		{
			UE_LOG(LogEnvGen, Error, TEXT("cannot decode procfill mask %s"), *File);
			return false;
		}
		ProcfillDebug = MakeTexture(TEXT("T_ProcfillDebug"),
			Width, Height, TSF_BGRA8, Bytes.GetData(), false, State->Packages, TC_VectorDisplacementmap);
		ProcfillDebug->Filter = TF_Nearest;
	}
	const TArray<uint8> Noise = DetailNoise();
	UTexture2D* Detail = MakeTexture(TEXT("T_Detail"), DetailPixels, DetailPixels, TSF_G8, Noise.GetData(), false, State->Packages);
	const auto MakeScanTextures = [&](FLayer& Layer)
	{
		const FString Name = Layer.Name.ToString();
		const FScan& Scan = Layer.Scan;
		Layer.Colour = MakeTexture(TEXT("T_") + Name + TEXT("_Colour"), Scan.Width, Scan.Height, TSF_BGRA8, Scan.Colour.GetData(), true, State->Packages);
		Layer.Normal = MakeTexture(TEXT("T_") + Name + TEXT("_Normal"), Scan.Width, Scan.Height, TSF_BGRA8, Scan.Normal.GetData(), false, State->Packages, TC_Normalmap);
		Layer.Rough = MakeTexture(TEXT("T_") + Name + TEXT("_Rough"), Scan.Width, Scan.Height, TSF_G8, Scan.Rough.GetData(), false, State->Packages);
		Layer.Relief = MakeTexture(TEXT("T_") + Name + TEXT("_Relief"), Scan.Width, Scan.Height, TSF_G8, Scan.Relief.GetData(), false, State->Packages);
	};
	for (FLayer& Layer : Manifest.Layers) MakeScanTextures(Layer);
	for (FLayer& Layer : Manifest.Rubble) MakeScanTextures(Layer);
	UTexture2D* ColourCondition = nullptr;
	if (bCalibratedTurf)
	{
		TArray64<uint8> Pixels = MoveTemp(VerifiedControlPixels.FindChecked(Manifest.Turf.ColourConditionFile));
		ColourCondition = MakeTexture(TEXT("T_TurfColourCondition"), Manifest.Turf.ControlPixels, Manifest.Turf.ControlPixels, TSF_BGRA8, Pixels.GetData(), false, State->Packages, TC_VectorDisplacementmap);
	}
	UTexture2D* Growth = nullptr;
	if (!Manifest.Turf.GrowthFile.IsEmpty())
	{
		TArray64<uint8> Bytes;
		int32 Width = 0, Height = 0;
		if (bCalibratedTurf)
		{
			Bytes = MoveTemp(VerifiedControlPixels.FindChecked(Manifest.Turf.GrowthFile));
			Width = Height = Manifest.Turf.ControlPixels;
		}
		else if (!DecodePng(Manifest.Directory / Manifest.Turf.GrowthFile, ERGBFormat::BGRA, 8, Bytes, Width, Height))
		{
			UE_LOG(LogEnvGen, Error, TEXT("cannot decode %s"), *Manifest.Turf.GrowthFile);
			return false;
		}
		MarkWoods(Bytes, Width, Height);
		Growth = MakeTexture(TEXT("T_TurfGrowth"), Width, Height, TSF_BGRA8, Bytes.GetData(), false, State->Packages, TC_VectorDisplacementmap);
		// Grass maps need the full control before pixel streaming demand exists.
		Growth->NeverStream = true;
		Growth->PostEditChange();
	}
	UTexture2D* Condition = nullptr;
	if (!Manifest.Turf.ConditionFile.IsEmpty())
	{
		TArray64<uint8> Bytes;
		int32 Width = 0, Height = 0;
		if (bCalibratedTurf)
		{
			Bytes = MoveTemp(VerifiedControlPixels.FindChecked(Manifest.Turf.ConditionFile));
			Width = Height = Manifest.Turf.ControlPixels;
		}
		else if (!DecodePng(Manifest.Directory / Manifest.Turf.ConditionFile, ERGBFormat::BGRA, 8, Bytes, Width, Height))
		{
			UE_LOG(LogEnvGen, Error, TEXT("cannot decode %s"), *Manifest.Turf.ConditionFile);
			return false;
		}
		Condition = MakeTexture(TEXT("T_TurfCondition"), Width, Height, TSF_BGRA8, Bytes.GetData(), false, State->Packages, TC_VectorDisplacementmap);
		// Vertex mip-zero reads cannot rely on pixel-driven streaming demand.
		Condition->NeverStream = true;
		Condition->PostEditChange();
	}
	UTexture2D* NearCondition = nullptr;
	if (bCalibratedTurf)
	{
		const TArray64<uint8>& Pixels = VerifiedControlPixels.FindChecked(Manifest.Turf.NearConditionFile);
		NearCondition = MakeTexture(TEXT("T_TurfNearCondition"), Manifest.Turf.ControlPixels, Manifest.Turf.ControlPixels,
			TSF_BGRA8, Pixels.GetData(), false, State->Packages, TC_VectorDisplacementmap);
		// Near physical response samples mip zero in the vertex stage, without pixel streaming demand.
		NearCondition->NeverStream = true;
		NearCondition->MipGenSettings = TMGS_SimpleAverage;
		NearCondition->LODBias = 0;
		NearCondition->PostEditChange();
	}
	const FLawnTextures Lawn = MakeLawnTextures(Manifest.Turf, ColourCondition, State->Packages);
	TArray<ULandscapeGrassType*> GrassTypes;
	if (Manifest.Layers.ContainsByPredicate([](const FLayer& Layer) { return Layer.Name == GrassLayer; }))
	{
		if (Manifest.Turf.Varieties.IsEmpty() || !Growth)
		{
			UE_LOG(LogEnvGen, Error, TEXT("the manifest has a grass class and no turf or growth map: rebuild the pipeline"));
			return false;
		}
		for (int32 Index = 0; Index < Manifest.Turf.Varieties.Num(); ++Index)
		{
			const FTuftVariety& Tuft = Manifest.Turf.Varieties[Index];
			ULandscapeGrassType* GrassType = NewAsset<ULandscapeGrassType>(TEXT("LGT_Grass_") + Tuft.Name.ToString(), State->Packages);
			GrassTypes.Add(GrassType);
			FGrassVariety& Variety = GrassType->GrassVarieties.AddDefaulted_GetRef();
			Variety.GrassMesh = MakeGrassTuft(MakeBladeMaterial(Macro, Growth, Condition, NearCondition, RootBoundary, RootFallback, StreetscapeMask, Lawn, Manifest, Tuft, State->Packages), Tuft, Manifest.Turf.BladeColours, Index, State->Packages);
			if (!Variety.GrassMesh) return false;
			Variety.GrassDensity = FPerPlatformFloat(Tuft.DensityPer100M2);
			Variety.StartCullDistance = FPerPlatformInt(Tuft.StartCullCm);
			Variety.EndCullDistance = FPerPlatformInt(Tuft.EndCullCm);
			// The materials sink a tuft into the ground before it is culled, so they must act at every distance.
			Variety.InstanceWorldPositionOffsetDisableDistance = 0;
			Variety.Scaling = EGrassScaling::Uniform;
			Variety.ScaleX = FFloatInterval(Tuft.ScaleMin, Tuft.ScaleMax);
			Variety.bCastDynamicShadow = Tuft.bCastsShadow;
			Variety.RandomRotation = true;
			Variety.bUseGrid = false;
			Variety.AlignToSurface = true;
		}
	}
	UTexture2D* ProcfillGrowth = !Manifest.ProcfillGrowthFile.IsEmpty() && Manifest.ProcfillGrowthFile == Manifest.Turf.GrowthFile ? Growth : nullptr;
	UMaterial* Material = MakeGroundMaterial(Macro, Ratio, Survey, OrthoMasks, OrthoColour, FallbackWeights, Grain, Lawn, RootBoundary, RootFallback, StreetscapeMask, ProcfillGrowth, ProcfillDebug, Manifest, Detail, Growth, Manifest.Tile.Vertices - 1, Manifest.Tile.Scale.X, Manifest.AlbedoScale, Manifest.Layers, GrassTypes, State->Packages);
	for (FLayer& Layer : Manifest.Layers)
	{
		Layer.Info = NewAsset<ULandscapeLayerInfoObject>(TEXT("LI_") + Layer.Name.ToString(), State->Packages);
		Layer.Info->SetLayerName(Layer.Name, false);
	}

	const int32 GroundStencil = int32(Manifest.StencilClasses->GetNumberField(TEXT("ground")));
	State->Landscape = ImportLandscape(State->World, TEXT("EnvGenLandscape"), Manifest.Tile, State->HeightBytes, Material, GroundStencil, Manifest.Layers);
	// Nanite: the ground's detail follows the screen with no rings where it changes, and its shape can be displaced.
	FBoolProperty* NaniteOn = FindFProperty<FBoolProperty>(ALandscapeProxy::StaticClass(), TEXT("bEnableNanite"));
	check(NaniteOn);
	NaniteOn->SetPropertyValue_InContainer(State->Landscape, true);
	// Built here and now: nothing may be saved before it is there.
	IConsoleVariable* Threaded = IConsoleManager::Get().FindConsoleVariable(TEXT("landscape.Nanite.MultithreadBuild"));
	check(Threaded);
	Threaded->Set(0, ECVF_SetByCode);
	State->Landscape->UpdateNaniteRepresentation(nullptr);
	UE_LOG(LogEnvGen, Display, TEXT("ground Nanite components: %d"), State->Landscape->NaniteComponents.Num());
	if (State->Landscape->NaniteComponents.IsEmpty())
	{
		UE_LOG(LogEnvGen, Error, TEXT("the ground has no Nanite mesh, so its potholes would be flat"));
		return false;
	}
	// Terrain relief is static; its material offset does not require a shadow-cache invalidation each frame.
	State->Landscape->ShadowCacheInvalidationBehavior = EShadowCacheInvalidationBehavior::Rigid;
	for (ULandscapeComponent* Component : State->Landscape->LandscapeComponents)
	{
		Component->ShadowCacheInvalidationBehavior = EShadowCacheInvalidationBehavior::Rigid;
		Component->MarkRenderStateDirty();
	}
	if (Manifest.Surround)
	{
		UTexture2D* SurroundColour = MakeTexture(TEXT("T_SurroundColour"), SurroundColourSize.X, SurroundColourSize.Y, TSF_BGRA8, SurroundColourBytes.GetData(), true,
			State->Packages);
		UMaterial* SurroundMaterial = MakeSurroundMaterial(SurroundColour, Manifest.Surround->Vertices - 1, Manifest.AlbedoScale, State->Packages);
		State->Surround = ImportLandscape(State->World, TEXT("EnvGenSurround"), *Manifest.Surround, SurroundHeightBytes, SurroundMaterial, GroundStencil, TArray<FLayer>());
	}
	UMaterial* ContextMaterial = nullptr;
	if (!GeometryColourBytes.IsEmpty())
	{
		UTexture2D* Image = MakeTexture(TEXT("T_ContextGeometryColour"), GeometryWidth, GeometryHeight, TSF_BGRA8, GeometryColourBytes.GetData(), true, State->Packages);
		ContextMaterial = MakeSurroundMaterial(Image, Manifest.Surround->Vertices - 1, Manifest.AlbedoScale, State->Packages, true);
	}
	if (!BuildEnvGenContext(State->World, ManifestPath, ContextMaterial, State->Packages, State->ContextGeometry, Error))
	{
		UE_LOG(LogEnvGen, Error, TEXT("context geometry: %s"), *Error);
		return false;
	}
	double FarLowestCm = UE_BIG_NUMBER;
	if (!EnvGenTileOnly() && !EnvGenAddFarHills(State->World, ManifestPath, State->Packages, FarLowestCm, Error))
	{
		UE_LOG(LogEnvGen, Error, TEXT("%s"), *Error);
		return false;
	}
	if (Manifest.Surround)
	{
		AddHorizon(State->World, *Manifest.Surround, SurroundHeightBytes, SurroundColourBytes, Manifest.AlbedoScale, State->Packages, FarLowestCm);
	}
	else
	{
		AddHorizon(State->World, Manifest.Tile, State->HeightBytes, MacroBytes, Manifest.AlbedoScale, State->Packages, FarLowestCm);
	}
	if (!Manifest.WashesFile.IsEmpty())
	{
		const FLayer* Soil = Manifest.Layers.FindByPredicate([](const FLayer& Layer) { return Layer.Name == SoilLayer; });
		if (!EnvGenAddDryland(State->World, ManifestPath, MaterialsDirectory, Soil ? Soil->MeanColour : FLinearColor(0.22f, 0.16f, 0.11f), State->Packages, State->Dryland, Error))
		{
			UE_LOG(LogEnvGen, Error, TEXT("%s"), *Error);
			return false;
		}
	}
	if (!State->Trees.IsEmpty())
	{
		State->TreeActor = AddTrees(State->World, Manifest, State->HeightBytes, State->Trees, TreeMeshes, State->TreesPlaced);
	}
	if (StreetscapeMaskWidth > 0)
	{
		// Nothing grows up through a road. The mask runs east by row and north by column.
		Understory.RemoveAll([&](const FTree& Plant)
		{
			const int32 Row = FMath::Clamp(int32((Plant.EastM * 100 / Manifest.TileSizeCm + 0.5) * StreetscapeMaskHeight), 0, StreetscapeMaskHeight - 1);
			const int32 Across = FMath::Clamp(int32((Plant.NorthM * 100 / Manifest.TileSizeCm + 0.5) * StreetscapeMaskWidth), 0, StreetscapeMaskWidth - 1);
			return StreetscapeMaskBytes[int64(Row) * StreetscapeMaskWidth + Across] < 128;
		});
	}
	if (!Understory.IsEmpty())
	{
		int32 Placed = 0;
		AActor* Young = AddTrees(State->World, Manifest, State->HeightBytes, Understory, TreeMeshes, Placed);
		Young->SetActorLabel(TEXT("EnvGenUnderstory"));
		UE_LOG(LogEnvGen, Display, TEXT("understory: %d plants"), Placed);
	}
	// Dry land has put its own trees in the surround.
	if (Manifest.WashesFile.IsEmpty() && !State->ContextGeometry.Trees.IsEmpty())
	{
		if (TreeMeshes.IsEmpty() && !LoadTreeMeshes(MaterialsDirectory, TreeMeshes, Error))
		{
			UE_LOG(LogEnvGen, Error, TEXT("%s"), *Error);
			return false;
		}
		TArray<FTree> Distant;
		for (const FEnvGenContextTree& Tree : State->ContextGeometry.Trees)
		{
			FTree& Out = Distant.AddDefaulted_GetRef();
			Out.EastM = Tree.FootCm.Y / 100;
			Out.NorthM = Tree.FootCm.X / 100;
			Out.HeightM = Tree.HeightM;
			Out.CrownRadiusM = Tree.CrownRadiusM;
			Out.YawDeg = Tree.YawDeg;
			Out.Kind = Tree.bConifer ? TEXT("conifer") : TEXT("broadleaf");
			Out.FootCm = Tree.FootCm.Z;
		}
		int32 Placed = 0;
		AddTrees(State->World, Manifest, State->HeightBytes, Distant, TreeMeshes, Placed, true);
		if (Placed != Distant.Num())
		{
			UE_LOG(LogEnvGen, Error, TEXT("context trees: %d of %d placed"), Placed, Distant.Num());
			return false;
		}
	}
	if (!State->Buildings.IsEmpty())
	{
		UMaterial* BuildingMaterial = MakeBuildingMaterial(Manifest.RoofRoughness, State->Packages);
		State->BuildingActors = AddBuildings(State->World, Manifest, State->HeightBytes, State->Buildings, BuildingMaterial, State->Packages, State->BuildingsPlaced);
	}
	if (!BuildEnvGenStreetscape(State->World, ManifestPath,
		StreetscapeHeight,
		State->Packages, State->StreetscapeActors, State->StreetscapeReceipt, Error))
	{
		UE_LOG(LogEnvGen, Error, TEXT("%s"), *Error);
		return false;
	}
	State->StreetscapeReceipt->SetNumberField(TEXT("streetscape_lod0_components"),
		LockEnvGenStreetscapeTerrainLOD(State->Landscape, State->StreetscapeActors));
	if (!EnvGenTileOnly())
	{
		if (!AddEnvGenAtmosphere(State->World, Manifest.Lighting, State->Packages, Error))
		{
			UE_LOG(LogEnvGen, Error, TEXT("%s"), *Error);
			return false;
		}
		AddSiteInfo(State->World, Manifest);
		APlayerStart* PlayerStart = State->World->SpawnActor<APlayerStart>(FVector(0, 0, 150), FRotator::ZeroRotator);
		PlayerStart->SetActorLabel(TEXT("EnvGenPlayerStart"));
		State->World->GetWorldSettings()->DefaultGameMode = AEnvGenGameMode::StaticClass();
	}
	for (UPackage* Package : State->Packages)
	{
		ForEachObjectWithPackage(Package, [&](UObject* Object)
		{
			if (UMaterial* Generated = Cast<UMaterial>(Object))
			{
				State->MaterialErrors += CompileErrors(Generated);
			}
			return true;
		});
	}
	return true;
}

bool FEnvGenLevelBuild::Finish(float DeltaSeconds, bool& bSucceeded)
{
	State->Waited += DeltaSeconds;
	++State->Frames;
	const bool bMerged = State->Frames > MinMergeFrames && State->Landscape->IsUpToDate() && (!State->Surround || State->Surround->IsUpToDate());
	if (!bMerged && State->Waited < MergeTimeoutSeconds)
	{
		return false;
	}

	const FManifest& Manifest = State->Manifest;
	int32 Missed = 0;
	TArray<const AActor*> Standing;
	Standing.Add(State->TreeActor);
	Standing.Append(State->BuildingActors);
	Standing.Append(State->StreetscapeActors);
	const double WorstCm = WorstSurfaceErrorCm(State->World, Manifest, State->HeightBytes, Standing, Missed);
	const int32 Components = State->Landscape->LandscapeComponents.Num();
	const int32 TargetLayers = State->Landscape->GetTargetLayers().Num();
	const int32 WeightError = WorstWeightError(State->Landscape, Manifest);
	const bool bSurfaceOk = Missed == 0 && WorstCm <= SurfaceToleranceCm;
	const bool bWeightsOk = TargetLayers == Manifest.Layers.Num() && WeightError <= WeightTolerance;
	int32 TreesChecked = 0, TreesMissed = 0;
	const double TreeTopCm = State->TreeActor ? WorstTreeTopErrorCm(State->TreeActor, Manifest, State->HeightBytes, State->Trees, TreesChecked, TreesMissed) : 0;
	const bool bTreesOk = State->TreesPlaced == State->Trees.Num() && TreesMissed == 0 && TreeTopCm <= SurfaceToleranceCm;
	int32 BuildingsChecked = 0, BuildingsMissed = 0;
	int32 BuildingsOff = 0;
	const double BuildingTopCm = State->Buildings.IsEmpty() ? 0 : WorstBuildingTopErrorCm(State->World, Manifest, State->Buildings, State->TreeActor, State->StreetscapeActors, BuildingsChecked, BuildingsMissed, &BuildingsOff);
	// Where mapped outlines overlap, as in a terrace, a taller neighbour stands over the point checked: a few
	// in a hundred are let pass and counted in the receipt; more than that is a fault in the build.
	const int32 BuildingsOffAllowed = FMath::Max(1, State->Buildings.Num() / 50);
	int32 BuildingNaniteMeshes = 0;
	for (AActor* Actor : State->BuildingActors)
	{
		const UStaticMesh* Mesh = CastChecked<AStaticMeshActor>(Actor)->GetStaticMeshComponent()->GetStaticMesh();
		BuildingNaniteMeshes += Mesh->HasValidNaniteData() ? 1 : 0;
	}
	const bool bBuildingsOk = State->BuildingsPlaced == State->Buildings.Num() && BuildingsMissed <= BuildingsOffAllowed && BuildingsOff <= BuildingsOffAllowed
		&& BuildingNaniteMeshes == State->BuildingActors.Num();
	TSharedRef<FJsonObject> Receipt = MakeShared<FJsonObject>();
	FString ContextError;
	const bool bContextOk = FinishEnvGenContext(State->Surround, State->ContextGeometry, Receipt, ContextError);
	Receipt->SetBoolField(TEXT("context_geometry_ok"), bContextOk);
	Receipt->SetStringField(TEXT("context_geometry_error"), ContextError);
	EnvGenApplyWeather(State->Packages);
	const bool bSaved = bContextOk && UEditorLoadingAndSavingUtils::SavePackages(State->Packages, false) && UEditorLoadingAndSavingUtils::SaveMap(State->World, State->MapPath);
	const bool bMaterialsOk = State->MaterialErrors == 0;
	bSucceeded = bMerged && bSurfaceOk && bWeightsOk && bMaterialsOk && bTreesOk && bBuildingsOk && bSaved;

	Receipt->Values.Append(State->StreetscapeReceipt->Values);
	Receipt->SetStringField(TEXT("map"), State->MapPath);
	Receipt->SetStringField(TEXT("engine"), FEngineVersion::Current().ToString());
	Receipt->SetNumberField(TEXT("landscape_components"), Components);
	Receipt->SetNumberField(TEXT("surround_components"), State->Surround ? State->Surround->LandscapeComponents.Num() : 0);
	Receipt->SetBoolField(TEXT("edit_layers_merged"), bMerged);
	Receipt->SetNumberField(TEXT("merge_seconds"), State->Waited);
	Receipt->SetNumberField(TEXT("surface_points_missed"), Missed);
	Receipt->SetNumberField(TEXT("surface_worst_error_cm"), WorstCm);
	Receipt->SetNumberField(TEXT("surface_tolerance_cm"), SurfaceToleranceCm);
	Receipt->SetBoolField(TEXT("surface_ok"), bSurfaceOk);
	Receipt->SetNumberField(TEXT("target_layers"), TargetLayers);
	Receipt->SetNumberField(TEXT("weights_worst_error"), WeightError);
	Receipt->SetNumberField(TEXT("weights_tolerance"), WeightTolerance);
	Receipt->SetBoolField(TEXT("weights_ok"), bWeightsOk);
	Receipt->SetNumberField(TEXT("material_compile_errors"), State->MaterialErrors);
	Receipt->SetBoolField(TEXT("materials_ok"), bMaterialsOk);
	Receipt->SetNumberField(TEXT("dryland_meshes"), State->Dryland.Meshes);
	Receipt->SetNumberField(TEXT("dryland_instances"), State->Dryland.Instances);
	Receipt->SetNumberField(TEXT("trees_in_inventory"), State->Trees.Num());
	Receipt->SetNumberField(TEXT("trees_placed"), State->TreesPlaced);
	Receipt->SetNumberField(TEXT("trees_traced"), TreesChecked);
	Receipt->SetNumberField(TEXT("trees_traces_missed"), TreesMissed);
	Receipt->SetNumberField(TEXT("tree_top_worst_shortfall_cm"), TreeTopCm);
	Receipt->SetBoolField(TEXT("trees_ok"), bTreesOk);
	Receipt->SetNumberField(TEXT("buildings_in_inventory"), State->Buildings.Num());
	Receipt->SetNumberField(TEXT("buildings_placed"), State->BuildingsPlaced);
	Receipt->SetNumberField(TEXT("buildings_traced"), BuildingsChecked);
	Receipt->SetNumberField(TEXT("buildings_traces_missed"), BuildingsMissed);
	Receipt->SetNumberField(TEXT("building_top_worst_error_cm"), BuildingTopCm);
	Receipt->SetNumberField(TEXT("buildings_top_off"), BuildingsOff);
	Receipt->SetNumberField(TEXT("buildings_top_off_allowed"), BuildingsOffAllowed);
	TArray<TSharedPtr<FJsonValue>> BuildingTerrainLifts;
	for (const FBuilding& Building : State->Buildings) { BuildingTerrainLifts.Add(MakeShared<FJsonValueNumber>(Building.TerrainLiftCm)); }
	Receipt->SetArrayField(TEXT("building_terrain_lift_cm"), BuildingTerrainLifts);
	Receipt->SetNumberField(TEXT("building_meshes"), State->BuildingActors.Num());
	Receipt->SetNumberField(TEXT("building_nanite_meshes"), BuildingNaniteMeshes);
	Receipt->SetBoolField(TEXT("buildings_ok"), bBuildingsOk);
	Receipt->SetBoolField(TEXT("saved"), bSaved);
	Receipt->SetBoolField(TEXT("succeeded"), bSucceeded);
	FString Json;
	FJsonSerializer::Serialize(Receipt, TJsonWriterFactory<>::Create(&Json));
	FFileHelper::SaveStringToFile(Json, *(FPaths::ProjectSavedDir() / TEXT("EnvGen") / TEXT("build_receipt.json")));

	UE_LOG(LogEnvGen, Display, TEXT("%s: %d components, merged=%d, surface worst error %.2f cm (%d missed), %d layers with worst weight error %d of 255, saved=%d"), *State->MapPath,
		Components, bMerged, WorstCm, Missed, TargetLayers, WeightError, bSaved);
	if (!bSucceeded)
	{
		UE_LOG(LogEnvGen, Error, TEXT("the level build failed its checks; see Saved/EnvGen/build_receipt.json"));
	}
	return true;
}
