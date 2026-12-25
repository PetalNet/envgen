#include "EnvGenWorldBuild.h"

#include "AssetRegistry/AssetRegistryModule.h"
#include "Components/StaticMeshComponent.h"
#include "Dom/JsonObject.h"
#include "Engine/StaticMesh.h"
#include "Engine/StaticMeshActor.h"
#include "Engine/Texture2D.h"
#include "Engine/World.h"
#include "EnvGenAtmosphere.h"
#include "EnvGenEnvironment.h"
#include "EnvGenTracks.h"
#include "Engine/TextureRenderTarget2D.h"
#include "EnvGenGameMode.h"
#include "EnvGenPaths.h"
#include "EnvGenWeather.h"
#include "EnvGenSiteInfo.h"
#include "EnvGenTiles.h"
#include "FileHelpers.h"
#include "GameFramework/PlayerStart.h"
#include "GameFramework/WorldSettings.h"
#include "HAL/FileManager.h"
#include "IImageWrapper.h"
#include "IImageWrapperModule.h"
#include "MaterialEditingLibrary.h"
#include "Materials/Material.h"
#include "Materials/MaterialExpressionConstant.h"
#include "Materials/MaterialExpressionTextureSampleParameter2D.h"
#include "Materials/MaterialInstanceConstant.h"
#include "MeshDescription.h"
#include "Misc/EngineVersion.h"
#include "Misc/FileHelper.h"
#include "Misc/PackageName.h"
#include "Misc/Paths.h"
#include "Modules/ModuleManager.h"
#include "PhysicsEngine/BodySetup.h"
#include "Serialization/JsonReader.h"
#include "Serialization/JsonSerializer.h"
#include "StaticMeshAttributes.h"
#include "StaticMeshCompiler.h"
#include "UObject/Package.h"

namespace
{
	const TCHAR* WorldMapPath = TEXT("/Game/EnvGen/Maps/Site");
	// The stand-in's edge hangs this far down, so no sky shows between it and a loaded neighbour.
	constexpr double SkirtCm = 3000;
	// The land around the map meets it this far below its edge, under the tiles' own skirts.
	constexpr double HoleTuckCm = 400;

	template <typename T>
	T* NewWorldAsset(const FString& Name, TArray<UPackage*>& Packages)
	{
		UPackage* Package = CreatePackage(*(EnvGenGeneratedPath() / Name));
		T* Asset = NewObject<T>(Package, *Name, RF_Public | RF_Standalone);
		FAssetRegistryModule::AssetCreated(Asset);
		Package->MarkPackageDirty();
		Packages.Add(Package);
		return Asset;
	}

	bool Decode(const FString& Path, ERGBFormat Format, int32 Depth, TArray64<uint8>& Out, int32& Width, int32& Height)
	{
		TArray<uint8> File;
		if (!FFileHelper::LoadFileToArray(File, *Path))
		{
			return false;
		}
		IImageWrapperModule& Module = FModuleManager::LoadModuleChecked<IImageWrapperModule>(TEXT("ImageWrapper"));
		TSharedPtr<IImageWrapper> Wrapper = Module.CreateImageWrapper(EImageFormat::PNG);
		if (!Wrapper || !Wrapper->SetCompressed(File.GetData(), File.Num()) || !Wrapper->GetRaw(Format, Depth, Out))
		{
			return false;
		}
		Width = Wrapper->GetWidth();
		Height = Wrapper->GetHeight();
		return true;
	}

	UMaterial* MakeFarMaterial(TArray<UPackage*>& Packages)
	{
		UMaterial* Material = NewWorldAsset<UMaterial>(TEXT("M_FarGround"), Packages);
		Material->TwoSided = true;
		auto* Colour = Cast<UMaterialExpressionTextureSampleParameter2D>(UMaterialEditingLibrary::CreateMaterialExpression(
			Material, UMaterialExpressionTextureSampleParameter2D::StaticClass(), -400, 0));
		Colour->ParameterName = TEXT("Colour");
		UMaterialEditingLibrary::ConnectMaterialProperty(Colour, TEXT("RGB"), MP_BaseColor);
		auto* Rough = Cast<UMaterialExpressionConstant>(UMaterialEditingLibrary::CreateMaterialExpression(
			Material, UMaterialExpressionConstant::StaticClass(), -400, 300));
		Rough->R = 0.95f;
		UMaterialEditingLibrary::ConnectMaterialProperty(Rough, TEXT(""), MP_Roughness);
		auto* Specular = Cast<UMaterialExpressionConstant>(UMaterialEditingLibrary::CreateMaterialExpression(
			Material, UMaterialExpressionConstant::StaticClass(), -400, 400));
		Specular->R = 0.2f;
		UMaterialEditingLibrary::ConnectMaterialProperty(Specular, TEXT(""), MP_Specular);
		UMaterialEditingLibrary::RecompileMaterial(Material);
		return Material;
	}

	/** A grid over the tile, north-up as the image is, with a skirt round its edge. */
	UStaticMesh* MakeFarMesh(const FString& Id, const TArray64<uint8>& Heights, int32 N, double LowM, double HighM, double TileCm,
		UMaterialInterface* Material, TArray<UPackage*>& Packages, double HoleCm = 0)
	{
		const uint16* Samples = reinterpret_cast<const uint16*>(Heights.GetData());
		const double Step = TileCm / (N - 1), Half = TileCm / 2;
		const auto Place = [&](int32 Row, int32 Column)
		{
			const double X = Half - Row * Step, Y = -Half + Column * Step;
			double Z = (LowM + double(Samples[Row * N + Column]) / 65535.0 * (HighM - LowM)) * 100.0;
			// Round a hole (the map itself, inside the land around it) the mesh tucks under what fills it.
			if (HoleCm > 0 && FMath::Abs(X) <= HoleCm / 2 + 1 && FMath::Abs(Y) <= HoleCm / 2 + 1)
			{
				Z -= HoleTuckCm;
			}
			return FVector3f(float(X), float(Y), float(Z));
		};
		FMeshDescription Description;
		FStaticMeshAttributes Attributes(Description);
		Attributes.Register();
		auto Positions = Attributes.GetVertexPositions();
		auto Normals = Attributes.GetVertexInstanceNormals();
		auto UVs = Attributes.GetVertexInstanceUVs();
		UVs.SetNumChannels(1);
		const FPolygonGroupID Group = Description.CreatePolygonGroup();
		Attributes.GetPolygonGroupMaterialSlotNames()[Group] = TEXT("Far");
		TArray<FVertexInstanceID> Corner;
		Corner.SetNum(N * N);
		for (int32 Row = 0; Row < N; ++Row)
		{
			for (int32 Column = 0; Column < N; ++Column)
			{
				const FVertexID Vertex = Description.CreateVertex();
				Positions[Vertex] = Place(Row, Column);
				const FVertexInstanceID Instance = Description.CreateVertexInstance(Vertex);
				const FVector3f North = Place(FMath::Max(Row - 1, 0), Column) - Place(FMath::Min(Row + 1, N - 1), Column);
				const FVector3f East = Place(Row, FMath::Min(Column + 1, N - 1)) - Place(Row, FMath::Max(Column - 1, 0));
				Normals[Instance] = FVector3f::CrossProduct(North, East).GetSafeNormal();
				UVs.Set(Instance, 0, FVector2f(float(Column) / (N - 1), float(Row) / (N - 1)));
				Corner[Row * N + Column] = Instance;
			}
		}
		for (int32 Row = 0; Row + 1 < N; ++Row)
		{
			for (int32 Column = 0; Column + 1 < N; ++Column)
			{
				const FVertexInstanceID A = Corner[Row * N + Column], B = Corner[Row * N + Column + 1];
				const FVertexInstanceID D = Corner[(Row + 1) * N + Column], E = Corner[(Row + 1) * N + Column + 1];
				const double MidX = Half - (Row + 0.5) * Step, MidY = -Half + (Column + 0.5) * Step;
				if (HoleCm > 0 && FMath::Abs(MidX) < HoleCm / 2 && FMath::Abs(MidY) < HoleCm / 2)
				{
					continue;
				}
				Description.CreatePolygon(Group, {A, D, B});
				Description.CreatePolygon(Group, {B, D, E});
			}
		}
		// The skirt: each edge vertex again, lower, joined to the edge.
		const auto Skirt = [&](int32 Row, int32 Column)
		{
			const FVertexID Vertex = Description.CreateVertex();
			Positions[Vertex] = Place(Row, Column) - FVector3f(0, 0, float(SkirtCm));
			const FVertexInstanceID Instance = Description.CreateVertexInstance(Vertex);
			Normals[Instance] = FVector3f(0, 0, 1);
			UVs.Set(Instance, 0, FVector2f(float(Column) / (N - 1), float(Row) / (N - 1)));
			return Instance;
		};
		const auto Edge = [&](int32 Row0, int32 Column0, int32 Row1, int32 Column1)
		{
			const FVertexInstanceID A = Corner[Row0 * N + Column0], B = Corner[Row1 * N + Column1];
			const FVertexInstanceID LowA = Skirt(Row0, Column0), LowB = Skirt(Row1, Column1);
			Description.CreatePolygon(Group, {A, LowA, B});
			Description.CreatePolygon(Group, {B, LowA, LowB});
		};
		for (int32 Index = 0; Index + 1 < N && HoleCm <= 0; ++Index)
		{
			Edge(0, Index, 0, Index + 1);
			Edge(N - 1, Index, N - 1, Index + 1);
			Edge(Index, 0, Index + 1, 0);
			Edge(Index, N - 1, Index + 1, N - 1);
		}
		UStaticMesh* Mesh = NewWorldAsset<UStaticMesh>(TEXT("SM_Far_") + Id, Packages);
		Mesh->GetStaticMaterials().Add(FStaticMaterial(Material, TEXT("Far")));
		Mesh->GetNaniteSettings().bEnabled = false;
		Mesh->SetNumSourceModels(1);
		Mesh->GetSourceModel(0).BuildSettings.bRecomputeNormals = false;
		Mesh->GetSourceModel(0).BuildSettings.DistanceFieldResolutionScale = 0;
		UStaticMesh::FBuildMeshDescriptionsParams Params;
		Params.bFastBuild = false;
		Params.bBuildSimpleCollision = false;
		Mesh->BuildFromMeshDescriptions({&Description}, Params);
		// Something to stand on until the tile itself has loaded.
		Mesh->CreateBodySetup();
		Mesh->GetBodySetup()->CollisionTraceFlag = CTF_UseComplexAsSimple;
		FStaticMeshCompilingManager::Get().FinishCompilation({Mesh});
		return Mesh;
	}
}

bool BuildEnvGenWorld(const FString& WorldManifestPath, FString& Error)
{
	FString Text;
	TSharedPtr<FJsonObject> Root;
	if (!FFileHelper::LoadFileToString(Text, *WorldManifestPath) || !FJsonSerializer::Deserialize(TJsonReaderFactory<>::Create(Text), Root) || !Root)
	{
		Error = TEXT("cannot read the world manifest");
		return false;
	}
	const TSharedPtr<FJsonObject> *Geo = nullptr, *Light = nullptr, *Stencils = nullptr, *Tile = nullptr;
	const TArray<TSharedPtr<FJsonValue>>* TileRows = nullptr;
	if (!Root->TryGetObjectField(TEXT("georeference"), Geo) || !Root->TryGetObjectField(TEXT("lighting"), Light)
		|| !Root->TryGetObjectField(TEXT("stencil_classes"), Stencils) || !Root->TryGetObjectField(TEXT("tile"), Tile)
		|| !Root->TryGetArrayField(TEXT("tiles"), TileRows) || TileRows->IsEmpty())
	{
		Error = TEXT("the world manifest lacks georeference, lighting, stencil_classes, tile or tiles");
		return false;
	}
	bool bRestricted = true;
	Root->TryGetBoolField(TEXT("internal_only"), bRestricted);
	if (bRestricted && !FParse::Param(FCommandLine::Get(), TEXT("EnvGenInternalBuild")))
	{
		Error = TEXT("internal or unclassified manifest: rebuild from permitted sources, or pass -EnvGenInternalBuild for private work");
		return false;
	}
	const double TileCm = (*Tile)->GetNumberField(TEXT("size_m")) * 100.0;

	UWorld* World = UEditorLoadingAndSavingUtils::NewBlankMap(false);
	if (!World)
	{
		Error = TEXT("could not create a blank map");
		return false;
	}
	EnvGenGeneratedPath() = TEXT("/Game/EnvGen/Generated");
	FString GeneratedDirectory, MapFile;
	if (!FPackageName::TryConvertLongPackageNameToFilename(EnvGenGeneratedPath(), GeneratedDirectory)
		|| !FPackageName::TryConvertLongPackageNameToFilename(WorldMapPath, MapFile, FPackageName::GetMapPackageExtension()))
	{
		Error = TEXT("cannot turn the world's package paths into file paths");
		return false;
	}
	const FString ReceiptPath = FPaths::ProjectSavedDir() / TEXT("EnvGen/build_receipt.json");
	IFileManager::Get().Delete(*ReceiptPath, false);
	IFileManager::Get().DeleteDirectory(*GeneratedDirectory, false, true);
	IFileManager::Get().Delete(*MapFile);

	TArray<UPackage*> Packages;
	FEnvGenLighting Lighting;
	Lighting.GridAzimuthDeg = (*Light)->GetNumberField(TEXT("grid_azimuth_deg"));
	Lighting.ElevationDeg = (*Light)->GetNumberField(TEXT("elevation_deg"));
	Lighting.SunLux = (*Light)->GetNumberField(TEXT("sun_lux"));
	Lighting.ExposureEv100 = (*Light)->GetNumberField(TEXT("exposure_ev100"));
	FString Day, SolarTime, Hours, Minutes;
	FDateTime Parsed;
	if ((*Light)->TryGetStringField(TEXT("date"), Day) && FDateTime::ParseIso8601(*Day, Parsed))
	{
		Lighting.DayOfYear = FMath::Clamp(Parsed.GetDayOfYear(), 1, 365);
	}
	if ((*Light)->TryGetStringField(TEXT("solar_time"), SolarTime) && SolarTime.Split(TEXT(":"), &Hours, &Minutes))
	{
		Lighting.SolarTimeHours = FCString::Atod(*Hours) + FCString::Atod(*Minutes) / 60.0;
	}
	if (!AddEnvGenAtmosphere(World, Lighting, Packages, Error))
	{
		return false;
	}

	AEnvGenSiteInfo* Site = World->SpawnActor<AEnvGenSiteInfo>();
	Site->SetActorLabel(TEXT("EnvGenSiteInfo"));
	Site->ProjectedCrs = (*Geo)->GetStringField(TEXT("crs"));
	Site->OriginEastingM = (*Geo)->GetNumberField(TEXT("origin_easting_m"));
	Site->OriginNorthingM = (*Geo)->GetNumberField(TEXT("origin_northing_m"));
	Site->OriginLatitudeDeg = (*Geo)->GetNumberField(TEXT("origin_latitude_deg"));
	Site->OriginLongitudeDeg = (*Geo)->GetNumberField(TEXT("origin_longitude_deg"));
	Site->OriginHeightM = (*Geo)->GetNumberField(TEXT("origin_height_m"));
	Site->VerticalDatum = (*Geo)->GetStringField(TEXT("vertical_datum"));
	Site->TrueNorthFromGridNorthDeg = (*Geo)->GetNumberField(TEXT("true_north_from_grid_north_deg"));
	Site->TileSizeCm = (*Tile)->GetNumberField(TEXT("world_size_m")) * 100.0;
	for (const auto& Class : (*Stencils)->Values)
	{
		Site->StencilClasses.Add(FName(*Class.Key), int32(Class.Value->AsNumber()));
	}
	AEnvGenEnvironment* Environment = World->SpawnActor<AEnvGenEnvironment>();
	Environment->SetActorLabel(TEXT("EnvGenEnvironment"));
	Environment->LatitudeDeg = Site->OriginLatitudeDeg;
	Environment->TrueNorthFromGridNorthDeg = Site->TrueNorthFromGridNorthDeg;
	Environment->Conditions.DayOfYear = Lighting.DayOfYear;
	Environment->Conditions.SolarTimeHours = float(Lighting.SolarTimeHours);
	Environment->Parameters = EnvGenConditionsCollection();
	Environment->Tracks->Parameters = Environment->Parameters;
	Environment->Tracks->Target = EnvGenTracksMap();
	EnvGenAddPrecipitation(World);

	UMaterial* FarMaterial = MakeFarMaterial(Packages);
	AEnvGenTiles* Loader = World->SpawnActor<AEnvGenTiles>();
	Loader->SetActorLabel(TEXT("EnvGenTiles"));
	Loader->TileSizeCm = TileCm;
	for (const auto& Row : *TileRows)
	{
		const TSharedPtr<FJsonObject>* Entry = nullptr;
		const TArray<TSharedPtr<FJsonValue>>* Offset = nullptr;
		FString Id, Level, HeightFile, ColourFile;
		double Vertices = 0, LowM = 0, HighM = 0;
		if (!Row->TryGetObject(Entry) || !(*Entry)->TryGetStringField(TEXT("id"), Id) || !(*Entry)->TryGetStringField(TEXT("level"), Level)
			|| !(*Entry)->TryGetArrayField(TEXT("offset_cm"), Offset) || Offset->Num() != 3
			|| !(*Entry)->TryGetStringField(TEXT("proxy_height"), HeightFile) || !(*Entry)->TryGetStringField(TEXT("proxy_colour"), ColourFile)
			|| !(*Entry)->TryGetNumberField(TEXT("proxy_vertices"), Vertices) || !(*Entry)->TryGetNumberField(TEXT("proxy_low_m"), LowM)
			|| !(*Entry)->TryGetNumberField(TEXT("proxy_high_m"), HighM))
		{
			Error = TEXT("invalid tile entry in the world manifest");
			return false;
		}
		if (!FPackageName::DoesPackageExist(Level))
		{
			Error = FString::Printf(TEXT("tile %s has no level at %s"), *Id, *Level);
			return false;
		}
		const int32 N = int32(Vertices);
		TArray64<uint8> Heights, Colour;
		int32 Width = 0, Height = 0, ColourWidth = 0, ColourHeight = 0;
		if (!Decode(HeightFile, ERGBFormat::Gray, 16, Heights, Width, Height) || Width != N || Height != N || N < 2
			|| !Decode(ColourFile, ERGBFormat::BGRA, 8, Colour, ColourWidth, ColourHeight))
		{
			Error = FString::Printf(TEXT("tile %s: cannot read its far stand-in images"), *Id);
			return false;
		}
		UTexture2D* Texture = NewWorldAsset<UTexture2D>(TEXT("T_Far_") + Id, Packages);
		Texture->Source.Init(ColourWidth, ColourHeight, 1, 1, TSF_BGRA8, Colour.GetData());
		Texture->SRGB = true;
		Texture->LODGroup = TEXTUREGROUP_World;
		Texture->AddressX = TA_Clamp;
		Texture->AddressY = TA_Clamp;
		Texture->PostEditChange();
		UMaterialInstanceConstant* Instance = NewWorldAsset<UMaterialInstanceConstant>(TEXT("MI_Far_") + Id, Packages);
		Instance->SetParentEditorOnly(FarMaterial);
		Instance->SetTextureParameterValueEditorOnly(FMaterialParameterInfo(TEXT("Colour")), Texture);
		Instance->PostEditChange();
		UStaticMesh* Mesh = MakeFarMesh(Id, Heights, N, LowM, HighM, TileCm, Instance, Packages);

		const FVector Where((*Offset)[0]->AsNumber(), (*Offset)[1]->AsNumber(), (*Offset)[2]->AsNumber());
		AStaticMeshActor* Proxy = World->SpawnActor<AStaticMeshActor>(Where, FRotator::ZeroRotator);
		Proxy->SetActorLabel(TEXT("EnvGenFar_") + Id);
		UStaticMeshComponent* Component = Proxy->GetStaticMeshComponent();
		Component->SetMobility(EComponentMobility::Static);
		Component->SetStaticMesh(Mesh);
		Component->SetCollisionProfileName(TEXT("BlockAll"));
		Component->SetCanEverAffectNavigation(false);
		Component->SetCastShadow(false);
		Component->bAffectDistanceFieldLighting = false;

		FEnvGenTile& Added = Loader->Tiles.AddDefaulted_GetRef();
		Added.Id = Id;
		Added.Level = TSoftObjectPtr<UWorld>(FSoftObjectPath(Level + TEXT(".") + FPackageName::GetShortName(Level)));
		Added.OffsetCm = Where;
		Added.Proxy = Proxy;
	}

	const TSharedPtr<FJsonObject>* Around = nullptr;
	if (Root->TryGetObjectField(TEXT("surround"), Around))
	{
		FString HeightFile, ColourFile;
		double Vertices = 0, LowM = 0, HighM = 0, SizeM = 0, HoleM = 0;
		TArray64<uint8> Heights, Colour;
		int32 Width = 0, Height = 0, ColourWidth = 0, ColourHeight = 0;
		if (!(*Around)->TryGetStringField(TEXT("height"), HeightFile) || !(*Around)->TryGetStringField(TEXT("colour"), ColourFile)
			|| !(*Around)->TryGetNumberField(TEXT("vertices"), Vertices) || !(*Around)->TryGetNumberField(TEXT("low_m"), LowM)
			|| !(*Around)->TryGetNumberField(TEXT("high_m"), HighM) || !(*Around)->TryGetNumberField(TEXT("size_m"), SizeM)
			|| !(*Around)->TryGetNumberField(TEXT("hole_m"), HoleM)
			|| !Decode(HeightFile, ERGBFormat::Gray, 16, Heights, Width, Height) || Width != int32(Vertices) || Height != Width
			|| !Decode(ColourFile, ERGBFormat::BGRA, 8, Colour, ColourWidth, ColourHeight))
		{
			Error = TEXT("invalid surround in the world manifest");
			return false;
		}
		UTexture2D* Texture = NewWorldAsset<UTexture2D>(TEXT("T_Surround"), Packages);
		Texture->Source.Init(ColourWidth, ColourHeight, 1, 1, TSF_BGRA8, Colour.GetData());
		Texture->SRGB = true;
		Texture->LODGroup = TEXTUREGROUP_World;
		Texture->AddressX = TA_Clamp;
		Texture->AddressY = TA_Clamp;
		Texture->PostEditChange();
		UMaterialInstanceConstant* Instance = NewWorldAsset<UMaterialInstanceConstant>(TEXT("MI_Surround"), Packages);
		Instance->SetParentEditorOnly(FarMaterial);
		Instance->SetTextureParameterValueEditorOnly(FMaterialParameterInfo(TEXT("Colour")), Texture);
		Instance->PostEditChange();
		UStaticMesh* Mesh = MakeFarMesh(TEXT("Surround"), Heights, int32(Vertices), LowM, HighM, SizeM * 100.0, Instance, Packages, HoleM * 100.0);
		AStaticMeshActor* Land = World->SpawnActor<AStaticMeshActor>(FVector::ZeroVector, FRotator::ZeroRotator);
		Land->SetActorLabel(TEXT("EnvGenSurround"));
		UStaticMeshComponent* Component = Land->GetStaticMeshComponent();
		Component->SetMobility(EComponentMobility::Static);
		Component->SetStaticMesh(Mesh);
		Component->SetCollisionProfileName(TEXT("NoCollision"));
		Component->SetCanEverAffectNavigation(false);
		Component->SetCastShadow(false);
		Component->bAffectDistanceFieldLighting = false;
	}

	// The first tile listed is the one nearest the middle; its own centre is on its ground.
	APlayerStart* PlayerStart = World->SpawnActor<APlayerStart>(Loader->Tiles[0].OffsetCm + FVector(0, 0, 250), FRotator::ZeroRotator);
	PlayerStart->SetActorLabel(TEXT("EnvGenPlayerStart"));
	World->GetWorldSettings()->DefaultGameMode = AEnvGenGameMode::StaticClass();

	EnvGenApplyWeather(Packages);
	const bool bSaved = UEditorLoadingAndSavingUtils::SavePackages(Packages, false) && UEditorLoadingAndSavingUtils::SaveMap(World, WorldMapPath);
	TSharedRef<FJsonObject> Receipt = MakeShared<FJsonObject>();
	Receipt->SetBoolField(TEXT("succeeded"), bSaved);
	Receipt->SetStringField(TEXT("map"), WorldMapPath);
	Receipt->SetStringField(TEXT("engine"), FEngineVersion::Current().ToString());
	Receipt->SetNumberField(TEXT("tiles"), Loader->Tiles.Num());
	FString ReceiptText;
	FJsonSerializer::Serialize(Receipt, TJsonWriterFactory<>::Create(&ReceiptText));
	FFileHelper::SaveStringToFile(ReceiptText, *ReceiptPath);
	if (!bSaved)
	{
		Error = TEXT("could not save the world level");
	}
	return bSaved;
}
