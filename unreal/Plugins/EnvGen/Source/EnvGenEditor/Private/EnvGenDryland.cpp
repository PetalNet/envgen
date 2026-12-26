#include "EnvGenDryland.h"

#include "EnvGenPaths.h"
#include "EnvGenSiteInfo.h"
#include "EnvGenWeather.h"

#include "AssetRegistry/AssetRegistryModule.h"
#include "Components/InstancedStaticMeshComponent.h"
#include "Dom/JsonObject.h"
#include "Engine/StaticMesh.h"
#include "Engine/StaticMeshActor.h"
#include "Engine/Texture2D.h"
#include "Engine/World.h"
#include "ImageUtils.h"
#include "MaterialEditingLibrary.h"
#include "Materials/Material.h"
#include "Materials/MaterialExpressionCameraPositionWS.h"
#include "Materials/MaterialExpressionCollectionParameter.h"
#include "Materials/MaterialExpressionConstant.h"
#include "Materials/MaterialExpressionCustom.h"
#include "Materials/MaterialExpressionPerInstanceRandom.h"
#include "Materials/MaterialExpressionTextureCoordinate.h"
#include "Materials/MaterialExpressionTextureSample.h"
#include "Materials/MaterialExpressionTime.h"
#include "Materials/MaterialExpressionVertexColor.h"
#include "Materials/MaterialExpressionVertexNormalWS.h"
#include "Materials/MaterialExpressionWorldPosition.h"
#include "Materials/MaterialParameterCollection.h"
#include "MeshDescription.h"
#include "Misc/FileHelper.h"
#include "Misc/Paths.h"
#include "Modules/ModuleManager.h"
#include "Serialization/JsonReader.h"
#include "Serialization/JsonSerializer.h"
#include "StaticMeshAttributes.h"
#include "UObject/Package.h"

DEFINE_LOG_CATEGORY_STATIC(LogEnvGenDryland, Log, All);

namespace
{
	constexpr int32 Columns = 8;
	// Past this a plant is drawn still: its leaves are far under a pixel, and a moving one costs its shadow again each frame.
	constexpr int32 StirCm = 2500;

	template <typename T>
	T* Asset(const FString& Name, TArray<UPackage*>& Packages)
	{
		UPackage* Package = CreatePackage(*(EnvGenGeneratedPath() / Name));
		T* Made = NewObject<T>(Package, *Name, RF_Public | RF_Standalone);
		FAssetRegistryModule::AssetCreated(Made);
		Package->MarkPackageDirty();
		Packages.Add(Package);
		return Made;
	}

	template <typename T>
	T* Node(UMaterial* Material, int32 X, int32 Y)
	{
		return CastChecked<T>(UMaterialEditingLibrary::CreateMaterialExpression(Material, T::StaticClass(), X, Y));
	}

	UMaterialExpression* Live(UMaterial* Material, const TCHAR* Name, int32 Y)
	{
		auto* Parameter = Node<UMaterialExpressionCollectionParameter>(Material, -900, Y);
		Parameter->Collection = EnvGenConditionsCollection();
		Parameter->ParameterName = Name;
		Parameter->ParameterId = Parameter->Collection->GetParameterId(Name);
		return Parameter;
	}

	struct FPin
	{
		const TCHAR* Name;
		UMaterialExpression* From;
		int32 Output = 0;
	};

	UMaterialExpressionCustom* Code(UMaterial* Material, ECustomMaterialOutputType Type, std::initializer_list<FPin> Pins, const TCHAR* Text, int32 Y)
	{
		auto* Custom = Node<UMaterialExpressionCustom>(Material, -400, Y);
		Custom->OutputType = Type;
		Custom->Inputs.Empty();
		for (const FPin& Pin : Pins)
		{
			FCustomInput& Input = Custom->Inputs.AddDefaulted_GetRef();
			Input.InputName = Pin.Name;
			Input.Input.Connect(Pin.Output, Pin.From);
		}
		Custom->Code = Text;
		return Custom;
	}

	/** A mesh as envgen/plants.py writes it. */
	bool ReadMesh(const FString& Path, FMeshDescription& Description, FString& Error)
	{
		TArray64<uint8> Bytes;
		uint32 Vertices = 0, Triangles = 0;
		const bool bRead = FFileHelper::LoadFileToArray(Bytes, *Path) && Bytes.Num() >= 12 && FMemory::Memcmp(Bytes.GetData(), "EGM1", 4) == 0;
		if (bRead)
		{
			FMemory::Memcpy(&Vertices, Bytes.GetData() + 4, 4);
			FMemory::Memcpy(&Triangles, Bytes.GetData() + 8, 4);
		}
		if (!bRead || Vertices == 0 || Triangles == 0 || Bytes.Num() != 12 + int64(Vertices) * 36 + int64(Triangles) * 12)
		{
			Error = FString::Printf(TEXT("%s is not a plant mesh"), *Path);
			return false;
		}
		const float* At = reinterpret_cast<const float*>(Bytes.GetData() + 12);
		const float* Way = At + int64(Vertices) * 3;
		const float* Uv = Way + int64(Vertices) * 3;
		const uint8* Paint = reinterpret_cast<const uint8*>(Uv + int64(Vertices) * 2);
		const uint32* Corner = reinterpret_cast<const uint32*>(Paint + int64(Vertices) * 4);
		FStaticMeshAttributes Attributes(Description);
		Attributes.Register();
		TVertexAttributesRef<FVector3f> Positions = Attributes.GetVertexPositions();
		TVertexInstanceAttributesRef<FVector3f> Normals = Attributes.GetVertexInstanceNormals();
		TVertexInstanceAttributesRef<FVector2f> Uvs = Attributes.GetVertexInstanceUVs();
		TVertexInstanceAttributesRef<FVector4f> Colours = Attributes.GetVertexInstanceColors();
		Uvs.SetNumChannels(1);
		const FPolygonGroupID Group = Description.CreatePolygonGroup();
		Attributes.GetPolygonGroupMaterialSlotNames()[Group] = FName(TEXT("Surface"));
		Description.ReserveNewVertices(Vertices);
		Description.ReserveNewVertexInstances(Vertices);
		Description.ReserveNewTriangles(Triangles);
		TArray<FVertexInstanceID> Corners;
		Corners.Reserve(Vertices);
		for (uint32 Index = 0; Index < Vertices; ++Index)
		{
			const FVertexID Vertex = Description.CreateVertex();
			Positions[Vertex] = FVector3f(At[Index * 3], At[Index * 3 + 1], At[Index * 3 + 2]);
			const FVertexInstanceID Instance = Description.CreateVertexInstance(Vertex);
			Normals[Instance] = FVector3f(Way[Index * 3], Way[Index * 3 + 1], Way[Index * 3 + 2]);
			Uvs.Set(Instance, 0, FVector2f(Uv[Index * 2], Uv[Index * 2 + 1]));
			// The build codes a colour to sRGB as it stores it, so a coded one is handed over decoded.
			const uint8* P = Paint + int64(Index) * 4;
			const FLinearColor Colour = FLinearColor(FColor(P[0], P[1], P[2], P[3]));
			Colours[Instance] = FVector4f(Colour.R, Colour.G, Colour.B, P[3] / 255.f);
			Corners.Add(Instance);
		}
		for (uint32 Index = 0; Index < Triangles; ++Index)
		{
			const uint32 A = Corner[Index * 3], B = Corner[Index * 3 + 1], C = Corner[Index * 3 + 2];
			if (A >= Vertices || B >= Vertices || C >= Vertices)
			{
				Error = FString::Printf(TEXT("%s has a corner it has no vertex for"), *Path);
				return false;
			}
			if (A != B && B != C && A != C)
			{
				// The file's outside is (B - A) x (C - A); the engine's is the other way about.
				Description.CreateTriangle(Group, {Corners[A], Corners[C], Corners[B]});
			}
		}
		return true;
	}

	UStaticMesh* MakeMesh(const FString& Name, const FString& Path, UMaterial* Material, bool bRock, bool bWoody, bool bSolid, TArray<UPackage*>& Packages, FString& Error)
	{
		FMeshDescription Description;
		if (!ReadMesh(Path, Description, Error))
		{
			return nullptr;
		}
		UStaticMesh* Mesh = Asset<UStaticMesh>(TEXT("SM_Dry_") + Name, Packages);
		Mesh->GetStaticMaterials().Add(FStaticMaterial(Material, FName(TEXT("Surface"))));
		Mesh->SetNumSourceModels(1);
		FMeshBuildSettings& Settings = Mesh->GetSourceModel(0).BuildSettings;
		Settings.bRecomputeNormals = false;
		Settings.bRecomputeTangents = true;
		Settings.bGenerateLightmapUVs = false;
		if (!bSolid)
		{
			// As a distance field a bush is one solid lump: it would shade itself black and smudge the ground round it.
			Settings.DistanceFieldResolutionScale = 0;
		}
		FMeshNaniteSettings& Nanite = Mesh->GetNaniteSettings();
		Nanite.bEnabled = true;
		// A bush simplified as triangles goes thin and then bald with distance; as volume it keeps its density.
		Nanite.ShapePreservation = bRock ? ENaniteShapePreservation::None : bWoody ? ENaniteShapePreservation::Voxelize : ENaniteShapePreservation::PreserveArea;
		UStaticMesh::FBuildMeshDescriptionsParams Params;
		Params.bBuildSimpleCollision = bRock;
		Params.bFastBuild = false;
		Mesh->BuildFromMeshDescriptions({&Description}, Params);
		return Mesh;
	}

	/** Bark, skin, spine and leaf in one material: the mesh carries its colours, and this the light, grain and stir. */
	UMaterial* PlantMaterial(TArray<UPackage*>& Packages)
	{
		UMaterial* Material = Asset<UMaterial>(TEXT("M_DryPlant"), Packages);
		Material->TwoSided = true;
		Material->SetShadingModel(MSM_TwoSidedFoliage);
		Material->bUsedWithInstancedStaticMeshes = true;
		Material->SetUsageByFlag(MATUSAGE_Nanite, true);
		auto* Paint = Node<UMaterialExpressionVertexColor>(Material, -900, 0);
		auto* Own = Node<UMaterialExpressionPerInstanceRandom>(Material, -900, 200);
		auto* Here = Node<UMaterialExpressionWorldPosition>(Material, -900, 300);
		Here->WorldPositionShaderOffset = WPT_ExcludeAllShaderOffsets;
		auto* Eye = Node<UMaterialExpressionCameraPositionWS>(Material, -900, 400);
		UMaterialExpressionCustom* Albedo = Code(Material, CMOT_Float3,
			{{TEXT("Paint"), Paint, 0}, {TEXT("Leafy"), Paint, 4}, {TEXT("Own"), Own}, {TEXT("Here"), Here}, {TEXT("Eye"), Eye},
			 {TEXT("Uv"), Node<UMaterialExpressionTextureCoordinate>(Material, -900, 100)}},
			TEXT(R"(#define H(q) frac(sin(dot(q,float3(127.1,311.7,74.7)))*43758.5453)
#define VN(p,o) { float3 i=floor(p), f=frac(p); f=f*f*(3-2*f); o=lerp(lerp(lerp(H(i),H(i+float3(1,0,0)),f.x),lerp(H(i+float3(0,1,0)),H(i+float3(1,1,0)),f.x),f.y),lerp(lerp(H(i+float3(0,0,1)),H(i+float3(1,0,1)),f.x),lerp(H(i+float3(0,1,1)),H(i+float3(1,1,1)),f.x),f.y),f.z); }
float3 colour=pow(max(Paint.rgb,0),2.2);
// No two plants are the same green, and dust greys some more than others.
float luma=dot(colour,float3(0.3,0.6,0.1));
float dusty=0.10+0.22*frac(Own*7.31);
colour=lerp(colour,luma*float3(1.16,1.02,0.80),dusty)*lerp(0.80,1.18,Own);
// Close to, wood and skin have a grain: fine fissures along the stem over blotches a thumb across.
float reach=distance(Here,Eye);
[branch] if(reach<900) {
  float near=1-smoothstep(250,900,reach);
  float3 at=fmod(Here,4096.0);
  float fine,blot; VN(at*float3(4.2,4.2,1.1),fine); VN(at*0.55,blot);
  float grain=lerp(1,0.66+0.62*fine,0.75)*lerp(1,0.78+0.44*blot,0.8);
  colour*=lerp(1,grain,near*(1-Leafy)*0.9);
  // A blade has a pale midrib and side veins running up from it, is mottled, and is dry along its edge.
  float side=abs(Uv.x-0.5)*2;
  float rib=exp(-side*side*260.0);
  float vein=pow(0.5+0.5*cos((Uv.y*7.0-side*1.6)*6.2832),14.0)*(1-side)*(1-rib);
  float blade=step(0.9,Leafy)*near;
  colour*=1+blade*(0.45*rib+0.22*vein-0.10+0.45*(blot-0.5)+0.35*(fine-0.5));
  colour=lerp(colour,luma*float3(1.75,1.35,0.70),blade*0.55*smoothstep(0.62,1.0,side+0.5*(blot-0.5))*saturate(blot*1.4-0.2));
}
#undef VN
#undef H
return colour;)"), 0);
		UMaterialEditingLibrary::ConnectMaterialProperty(Albedo, TEXT(""), MP_BaseColor);
		// Light through a leaf comes out yellower than it went in; wood lets none through.
		UMaterialExpressionCustom* Through = Code(Material, CMOT_Float3, {{TEXT("Colour"), Albedo}, {TEXT("Leafy"), Paint, 4}},
			TEXT("return saturate(Colour*float3(1.05,1.10,0.60)*1.05*smoothstep(0.4,1.0,Leafy));"), 400);
		UMaterialEditingLibrary::ConnectMaterialProperty(Through, TEXT(""), MP_SubsurfaceColor);
		UMaterialExpressionCustom* Rough = Code(Material, CMOT_Float1, {{TEXT("Leafy"), Paint, 4}, {TEXT("Here"), Here}, {TEXT("Eye"), Eye}},
			TEXT("return lerp(lerp(0.70,0.52,Leafy),0.9,smoothstep(600,4000,distance(Here,Eye)));"), 500);
		UMaterialEditingLibrary::ConnectMaterialProperty(Rough, TEXT(""), MP_Roughness);
		UMaterialExpressionCustom* Shine = Code(Material, CMOT_Float1, {{TEXT("Here"), Here}, {TEXT("Eye"), Eye}},
			TEXT("return lerp(0.35,0.12,smoothstep(500,3000,distance(Here,Eye)));"), 600);
		UMaterialEditingLibrary::ConnectMaterialProperty(Shine, TEXT(""), MP_Specular);
		// Twigs and leaves tremble each at its own time, and a whole bush leans a little: never one wave over the land.
		UMaterialExpressionCustom* Stir = Code(Material, CMOT_Float3,
			{{TEXT("Leafy"), Paint, 4}, {TEXT("Own"), Own}, {TEXT("Here"), Here}, {TEXT("Eye"), Eye}, {TEXT("Seconds"), Node<UMaterialExpressionTime>(Material, -900, 700)},
			 {TEXT("WindSpeed"), Live(Material, TEXT("WindSpeed"), 800)}, {TEXT("WindDirX"), Live(Material, TEXT("WindDirX"), 900)}, {TEXT("WindDirY"), Live(Material, TEXT("WindDirY"), 1000)}},
			TEXT(R"(float force=saturate(WindSpeed/12.0)*smoothstep(0.3,1.0,Leafy)*(1-smoothstep(1600,2400,distance(Here,Eye)));
float3 at=fmod(Here,4096.0);
float phase=Own*40.0;
float t=Seconds*(1.6+Own);
float slow=sin(t*1.1+phase)+0.6*sin(t*2.3+phase*1.7+at.z*0.02);
float3 quick=float3(sin(t*7.1+at.y*0.23+at.z*0.31),sin(t*8.3+at.x*0.27+at.z*0.19),sin(t*6.7+at.x*0.17+at.y*0.21));
return force*(float3(WindDirX,WindDirY,0)*(1.1+0.8*slow)*1.3+quick*0.55);)"), 800);
		UMaterialEditingLibrary::ConnectMaterialProperty(Stir, TEXT(""), MP_WorldPositionOffset);
		Material->MaxWorldPositionOffsetDisplacement = 6;
		UMaterialEditingLibrary::RecompileMaterial(Material);
		return Material;
	}

	UTexture2D* ReadTexture(const FString& Path, const FString& Name, bool bColour, bool bNormal, TArray<UPackage*>& Packages)
	{
		TArray64<uint8> Bytes;
		FImage Image;
		if (!FFileHelper::LoadFileToArray(Bytes, *Path) || !FImageUtils::DecompressImage(Bytes.GetData(), Bytes.Num(), Image))
		{
			return nullptr;
		}
		Image.ChangeFormat(ERawImageFormat::BGRA8, bColour ? EGammaSpace::sRGB : EGammaSpace::Linear);
		UTexture2D* Texture = Asset<UTexture2D>(Name, Packages);
		Texture->Source.Init(Image.SizeX, Image.SizeY, 1, 1, TSF_BGRA8, Image.RawData.GetData());
		Texture->SRGB = bColour;
		Texture->CompressionSettings = bNormal ? TC_Normalmap : bColour ? TC_Default : TC_Masks;
		// The scans' normal maps have green up, as OpenGL has it.
		Texture->bFlipGreenChannel = bNormal;
		Texture->LODGroup = bNormal ? TEXTUREGROUP_WorldNormalMap : TEXTUREGROUP_World;
		Texture->PostEditChange();
		return Texture;
	}

	UMaterial* RockMaterial(const FString& Set, const FString& Directory, const FLinearColor& Earth, TArray<UPackage*>& Packages, FString& Error)
	{
		UTexture2D* Colour = ReadTexture(Directory / Set + TEXT("_base_colour.jpg"), TEXT("T_Rock_") + Set, true, false, Packages);
		UTexture2D* Normal = ReadTexture(Directory / Set + TEXT("_normal.jpg"), TEXT("T_RockN_") + Set, false, true, Packages);
		UTexture2D* Packed = ReadTexture(Directory / Set + TEXT("_packed.jpg"), TEXT("T_RockP_") + Set, false, false, Packages);
		if (!Colour || !Normal || !Packed)
		{
			Error = FString::Printf(TEXT("cannot read the maps of rock scan %s in %s; run fetch-materials.ps1 again"), *Set, *Directory);
			return nullptr;
		}
		UMaterial* Material = Asset<UMaterial>(TEXT("M_Rock_") + Set, Packages);
		Material->bUsedWithInstancedStaticMeshes = true;
		Material->SetUsageByFlag(MATUSAGE_Nanite, true);
		const auto Sample = [&](UTexture2D* Texture, EMaterialSamplerType Type, int32 Y)
		{
			auto* Taken = Node<UMaterialExpressionTextureSample>(Material, -900, Y);
			Taken->Texture = Texture;
			Taken->SamplerType = Type;
			return Taken;
		};
		UMaterialExpression* Face = Sample(Colour, SAMPLERTYPE_Color, 0);
		UMaterialExpression* Bump = Sample(Normal, SAMPLERTYPE_Normal, 250);
		UMaterialExpression* Pack = Sample(Packed, SAMPLERTYPE_Masks, 500);
		// A stone is the colour of its scan, each a little its own; the earth it lies in has dusted its upper side.
		const FString Dust = FString::Printf(TEXT(R"(// Loose stone is the bedrock the soil came from, so it leans to the soil's own colour.
float3 earth=float3(%.4f,%.4f,%.4f);
float bright=dot(Face,float3(0.2126,0.7152,0.0722));
float3 stone=lerp(Face,earth*lerp(0.50,1.35,smoothstep(0.02,0.40,bright)),0.75)*lerp(0.78,1.12,Own)*lerp(float3(1.03,1.0,0.95),float3(0.96,1.0,1.04),frac(Own*5.7));
float3 at=fmod(Here,4096.0);
float mottle=0.5+0.25*sin(at.x*0.31+2.0*sin(at.y*0.17))+0.25*sin(at.y*0.43+2.0*sin(at.x*0.23));
float dust=saturate(N.z*1.4-0.3)*(0.26+0.20*mottle)*lerp(1.3,0.6,Pack.r);
return lerp(stone,earth,saturate(dust));)"), Earth.R, Earth.G, Earth.B);
		auto* Here = Node<UMaterialExpressionWorldPosition>(Material, -900, 750);
		UMaterialEditingLibrary::ConnectMaterialProperty(Code(Material, CMOT_Float3,
			{{TEXT("Face"), Face, 0}, {TEXT("Pack"), Pack, 0}, {TEXT("Own"), Node<UMaterialExpressionPerInstanceRandom>(Material, -900, 700)}, {TEXT("Here"), Here},
			 {TEXT("N"), Node<UMaterialExpressionVertexNormalWS>(Material, -900, 850)}}, *Dust, 0), TEXT(""), MP_BaseColor);
		UMaterialEditingLibrary::ConnectMaterialProperty(Bump, TEXT(""), MP_Normal);
		UMaterialEditingLibrary::ConnectMaterialProperty(Code(Material, CMOT_Float1, {{TEXT("Pack"), Pack, 0}}, TEXT("return lerp(0.6,1.0,Pack.g);"), 500), TEXT(""), MP_Roughness);
		// The scan was shaded half buried, where this one may not be.
		UMaterialEditingLibrary::ConnectMaterialProperty(Code(Material, CMOT_Float1, {{TEXT("Pack"), Pack, 0}}, TEXT("return lerp(0.7,1.0,Pack.r);"), 600), TEXT(""), MP_AmbientOcclusion);
		UMaterialEditingLibrary::RecompileMaterial(Material);
		return Material;
	}

	bool ReadJson(const FString& Path, TSharedPtr<FJsonObject>& Out)
	{
		FString Text;
		return FFileHelper::LoadFileToString(Text, *Path) && FJsonSerializer::Deserialize(TJsonReaderFactory<>::Create(Text), Out) && Out;
	}
}

bool EnvGenAddDryland(UWorld* World, const FString& ManifestPath, const FString& MaterialsDirectory, const FLinearColor& Earth,
	TArray<UPackage*>& Packages, FEnvGenDrylandCount& Count, FString& Error)
{
	TSharedPtr<FJsonObject> Manifest;
	const TSharedPtr<FJsonObject>* Dry = nullptr;
	if (!ReadJson(ManifestPath, Manifest))
	{
		Error = TEXT("cannot read the manifest for dry land");
		return false;
	}
	if (!Manifest->TryGetObjectField(TEXT("dryland"), Dry))
	{
		return true;
	}
	const FString Directory = FPaths::GetPath(ManifestPath);
	TArray64<uint8> Bytes;
	const int32 Total = (*Dry)->GetIntegerField(TEXT("count"));
	if (!FFileHelper::LoadFileToArray(Bytes, *(Directory / (*Dry)->GetStringField(TEXT("file")))) || Bytes.Num() != int64(Total) * Columns * 4)
	{
		Error = TEXT("the dry-land instances do not match the manifest; rebuild the pipeline");
		return false;
	}
	const float* Table = reinterpret_cast<const float*>(Bytes.GetData());
	const TSharedPtr<FJsonObject> Classes = Manifest->GetObjectField(TEXT("stencil_classes"));
	const FString Rocks = MaterialsDirectory / TEXT("rocks");
	TSharedPtr<FJsonObject> Scans;
	TMap<FString, UMaterial*> RockMaterials;
	UMaterial* Plants = PlantMaterial(Packages);

	AActor* Actor = World->SpawnActor<AActor>();
	Actor->SetActorLabel(TEXT("EnvGenDryland"));
	// What stands on the ground is not the ground, to whoever asks how high the ground is.
	Actor->Tags.Add(EnvGenStandingTag());
	USceneComponent* Root = NewObject<USceneComponent>(Actor, TEXT("Root"));
	Root->SetMobility(EComponentMobility::Static);
	Actor->SetRootComponent(Root);
	Actor->AddInstanceComponent(Root);
	Root->RegisterComponent();
	const auto Group = [&](const FString& Name, UStaticMesh* Mesh)
	{
		UInstancedStaticMeshComponent* Made = NewObject<UInstancedStaticMeshComponent>(Actor, *Name);
		Made->SetupAttachment(Root);
		Made->SetStaticMesh(Mesh);
		Made->SetMobility(EComponentMobility::Static);
		Actor->AddInstanceComponent(Made);
		return Made;
	};
	UInstancedStaticMeshComponent* Solid = Group(TEXT("Solid"), LoadObject<UStaticMesh>(nullptr, TEXT("/Engine/BasicShapes/Cylinder.Cylinder")));
	Solid->SetCollisionProfileName(TEXT("BlockAll"));
	Solid->SetVisibility(false);
	Solid->SetHiddenInGame(true);
	Solid->SetCastShadow(false);
	TArray<FTransform> Trunks;
	const double SolidHalfCm = Manifest->GetObjectField(TEXT("tile"))->GetNumberField(TEXT("size_m")) * 50 + 20000;
	for (const TSharedPtr<FJsonValue>& Value : (*Dry)->GetArrayField(TEXT("meshes")))
	{
		const TSharedPtr<FJsonObject> Entry = Value->AsObject();
		const FString Name = Entry->GetStringField(TEXT("name"));
		const int32 First = Entry->GetIntegerField(TEXT("first")), Number = Entry->GetIntegerField(TEXT("count"));
		if (First < 0 || Number <= 0 || int64(First) + Number > Total)
		{
			Error = FString::Printf(TEXT("dry land: %s has rows outside the table"), *Name);
			return false;
		}
		FString File, Scan;
		UMaterial* Material = Plants;
		const bool bRock = Entry->TryGetStringField(TEXT("scan"), Scan);
		if (bRock)
		{
			const TSharedPtr<FJsonObject>* Rock = nullptr;
			if ((!Scans && !ReadJson(Rocks / TEXT("rocks.json"), Scans)) || !Scans->TryGetObjectField(Scan, Rock))
			{
				Error = FString::Printf(TEXT("no rock scan '%s' in %s; run the rock conversion again"), *Scan, *Rocks);
				return false;
			}
			const FString Set = (*Rock)->GetStringField(TEXT("set"));
			UMaterial*& Known = RockMaterials.FindOrAdd(Set);
			if (!Known && !(Known = RockMaterial(Set, Rocks, Earth, Packages, Error)))
			{
				return false;
			}
			Material = Known;
			File = Rocks / (*Rock)->GetStringField(TEXT("file"));
		}
		else
		{
			File = Directory / Entry->GetStringField(TEXT("file"));
		}
		const FString Kind = Entry->GetStringField(TEXT("kind"));
		const bool bCactus = Kind.StartsWith(TEXT("saguaro")) || Kind == TEXT("barrel") || Kind == TEXT("cholla") || Kind == TEXT("prickly_pear");
		const bool bBoulder = Name.StartsWith(TEXT("boulder"));
		const bool bSolid = bBoulder || Kind == TEXT("saguaro");
		UStaticMesh* Mesh = MakeMesh(Name, File, Material, bRock, !bRock && !bCactus, bSolid, Packages, Error);
		if (!Mesh)
		{
			return false;
		}
		TArray<FTransform> Places;
		Places.Reserve(Number);
		const double Trunk = Entry->GetNumberField(TEXT("trunk_radius_cm"));
		for (int32 Index = First; Index < First + Number; ++Index)
		{
			const float* Row = Table + int64(Index) * Columns;
			const FTransform& Place = Places.Emplace_GetRef(FRotator(Row[4], Row[3], Row[5]), FVector(Row[0], Row[1], Row[2]), FVector(Row[6], Row[6], Row[7]));
			// Whoever walks or flies here does so on the tile and just past it.
			if (Trunk > 0 && FMath::Max(FMath::Abs(Row[0]), FMath::Abs(Row[1])) < SolidHalfCm)
			{
				// The engine's cylinder is 100 cm across and tall, centred on its origin. A trunk is solid to over a person's height.
				const double Tall = FMath::Min(Entry->GetNumberField(TEXT("height_cm")) * Row[7] * (Kind.StartsWith(TEXT("saguaro")) ? 1.0 : 0.45), 1100.0);
				Trunks.Emplace(FRotator::ZeroRotator, Place.GetLocation() + FVector(0, 0, Tall / 2), FVector(Trunk * Row[6] / 50, Trunk * Row[6] / 50, Tall / 100));
			}
		}
		UInstancedStaticMeshComponent* Instances = Group(Name, Mesh);
		Instances->InstancingRandomSeed = 1 + Count.Meshes;
		Instances->SetRenderCustomDepth(true);
		Instances->SetCustomDepthStencilValue(int32(Classes->GetNumberField(Entry->GetStringField(TEXT("stencil")))));
		Instances->WorldPositionOffsetDisableDistance = StirCm;
		Instances->bAffectDistanceFieldLighting = bSolid;
		if (bBoulder)
		{
			Instances->SetCollisionProfileName(TEXT("BlockAll"));
		}
		else
		{
			Instances->SetCollisionEnabled(ECollisionEnabled::NoCollision);
		}
		Instances->AddInstances(Places, false, false);
		Instances->RegisterComponent();
		++Count.Meshes;
		Count.Instances += Number;
	}
	Solid->AddInstances(Trunks, false, false);
	Solid->RegisterComponent();
	Count.Solid = Trunks.Num();
	UE_LOG(LogEnvGenDryland, Display, TEXT("dry land: %d meshes, %d instances, %d solid trunks"), Count.Meshes, Count.Instances, Count.Solid);
	return true;
}

bool EnvGenAddFarHills(UWorld* World, const FString& ManifestPath, TArray<UPackage*>& Packages, double& LowestCm, FString& Error)
{
	TSharedPtr<FJsonObject> Manifest;
	const TSharedPtr<FJsonObject>* Horizon = nullptr;
	if (!ReadJson(ManifestPath, Manifest))
	{
		Error = TEXT("cannot read the manifest for the horizon");
		return false;
	}
	if (!Manifest->TryGetObjectField(TEXT("horizon"), Horizon))
	{
		return true;
	}
	UMaterial* Material = Asset<UMaterial>(TEXT("M_FarHills"), Packages);
	Material->SetUsageByFlag(MATUSAGE_Nanite, true);
	auto* Paint = Node<UMaterialExpressionVertexColor>(Material, -900, 0);
	auto* Here = Node<UMaterialExpressionWorldPosition>(Material, -900, 200);
	auto* Dry = Node<UMaterialExpressionConstant>(Material, -900, 500);
	Dry->R = Manifest->HasField(TEXT("dryland")) ? 1.f : 0.f;
	UMaterialEditingLibrary::ConnectMaterialProperty(Code(Material, CMOT_Float3, {{TEXT("Paint"), Paint, 0}, {TEXT("Here"), Here}, {TEXT("Eye"), Node<UMaterialExpressionCameraPositionWS>(Material, -900, 400)}, {TEXT("Dry"), Dry}},
		TEXT(R"(#define H(q) frac(sin(dot(q,float2(127.1,311.7)))*43758.5453)
#define VN(p,o) { float2 i=floor(p), f=frac(p); f=f*f*(3-2*f); o=lerp(lerp(H(i),H(i+float2(1,0)),f.x),lerp(H(i+float2(0,1)),H(i+float2(1,1)),f.x),f.y); }
float a; VN(Here.xy/6100.0,a); float b; VN(Here.xy/1700.0+9.0,b); float c; VN(Here.xy/620.0+31.0,c);
#undef VN
// Shrubs and small trees a few metres across, thicker where the land is greener, until they are too far to tell apart.
// They darken what they cover and the bare ground between is as much paler, so the hill keeps its colour as they go.
float seen=Dry*(1-smoothstep(300000,1000000,distance(Here,Eye))), bush=0;
[branch] if (seen>0.01) {
 for (int k=0;k<2;k++) {
  float cell=k?430.0:760.0; float2 q=Here.xy/cell+k*37.0, i=floor(q); float2 id=fmod(i+8192.0,1024.0);
  float2 at=0.25+0.5*float2(H(id+3.0),H(id+11.0));
  float wide=0.24+0.20*H(id+7.0);
  bush=max(bush,step(H(id),0.30+0.45*b)*(1-smoothstep(wide*0.7,wide,length(q-i-at))));
 }
}
#undef H
return pow(max(Paint.rgb,0),2.2)*(0.72+0.22*a+0.18*b+0.16*c)*lerp(float3(1,1,1),lerp(float3(1.20,1.18,1.18),float3(0.42,0.50,0.40),bush),seen);)"), 0), TEXT(""), MP_BaseColor);
	const auto Fixed = [&](float Value, EMaterialProperty Property, int32 Y)
	{
		auto* Constant = Node<UMaterialExpressionConstant>(Material, -300, Y);
		Constant->R = Value;
		UMaterialEditingLibrary::ConnectMaterialProperty(Constant, TEXT(""), Property);
	};
	Fixed(0.95f, MP_Roughness, 300);
	Fixed(0.05f, MP_Specular, 400);
	UMaterialEditingLibrary::RecompileMaterial(Material);
	UStaticMesh* Mesh = MakeMesh(TEXT("FarHills"), FPaths::GetPath(ManifestPath) / (*Horizon)->GetStringField(TEXT("file")), Material, false, false, false, Packages, Error);
	if (!Mesh)
	{
		return false;
	}
	AStaticMeshActor* Actor = World->SpawnActor<AStaticMeshActor>();
	Actor->SetActorLabel(TEXT("EnvGenFarHills"));
	UStaticMeshComponent* Hills = Actor->GetStaticMeshComponent();
	Hills->SetStaticMesh(Mesh);
	// Seen, and nothing else: nobody gets there, and its shadows and bounce would cost more than they show.
	Hills->SetCollisionEnabled(ECollisionEnabled::NoCollision);
	Hills->SetCastShadow(false);
	Hills->bAffectDynamicIndirectLighting = false;
	Hills->bAffectDistanceFieldLighting = false;
	LowestCm = (*Horizon)->GetNumberField(TEXT("lowest_cm"));
	return true;
}
