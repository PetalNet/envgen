#include "EnvGenWeather.h"

#include "AssetRegistry/AssetRegistryModule.h"
#include "FileHelpers.h"
#include "MaterialEditingLibrary.h"
#include "Materials/Material.h"
#include "Materials/MaterialExpressionCollectionParameter.h"
#include "Materials/MaterialExpressionConstant.h"
#include "Components/StaticMeshComponent.h"
#include "Engine/StaticMesh.h"
#include "Engine/StaticMeshActor.h"
#include "Engine/World.h"
#include "Materials/MaterialExpressionCameraPositionWS.h"
#include "Materials/MaterialExpressionCustom.h"
#include "Materials/MaterialExpressionTextureCoordinate.h"
#include "Materials/MaterialExpressionTime.h"
#include "MeshDescription.h"
#include "StaticMeshAttributes.h"
#include "StaticMeshCompiler.h"
#include "Materials/MaterialExpressionGetMaterialAttributes.h"
#include "Materials/MaterialExpressionSetMaterialAttributes.h"
#include "Materials/MaterialInstanceConstant.h"
#include "Materials/MaterialExpressionVertexNormalWS.h"
#include "Materials/MaterialExpressionWorldPosition.h"
#include "Materials/MaterialParameterCollection.h"
#include "UObject/Package.h"

namespace
{
	const TCHAR* CollectionPath = TEXT("/Game/EnvGen/Shared/MPC_Conditions");
	// What AEnvGenEnvironment writes. Defaults are a dry summer day with no wind.
	const TPair<const TCHAR*, float> Scalars[] = {
		{TEXT("Season"), 0.5f}, {TEXT("Leaf"), 1.f}, {TEXT("Autumn"), 0.f}, {TEXT("Dormant"), 0.f}, {TEXT("Lush"), 0.7f}, {TEXT("Wetness"), 0.f}, {TEXT("Snow"), 0.f}, {TEXT("Rainfall"), 0.f}, {TEXT("Snowfall"), 0.f}, {TEXT("WindSpeed"), 0.f},
		{TEXT("WindDirX"), 1.f}, {TEXT("WindDirY"), 0.f}, {TEXT("Daylight"), 1.f}};
}

UMaterialParameterCollection* EnvGenConditionsCollection()
{
	const FString ObjectPath = FString(CollectionPath) + TEXT(".MPC_Conditions");
	if (UMaterialParameterCollection* Existing = LoadObject<UMaterialParameterCollection>(nullptr, *ObjectPath, nullptr, LOAD_NoWarn | LOAD_Quiet))
	{
		// A collection saved by an older build gains the scalars added since.
		bool bAdded = false;
		for (const auto& Scalar : Scalars)
		{
			if (!Existing->GetParameterId(Scalar.Key).IsValid())
			{
				FCollectionScalarParameter& Parameter = Existing->ScalarParameters.AddDefaulted_GetRef();
				Parameter.ParameterName = Scalar.Key;
				Parameter.DefaultValue = Scalar.Value;
				Parameter.Id = FGuid::NewGuid();
				bAdded = true;
			}
		}
		if (bAdded)
		{
			Existing->PostEditChange();
			Existing->MarkPackageDirty();
			UEditorLoadingAndSavingUtils::SavePackages({Existing->GetPackage()}, false);
		}
		return Existing;
	}
	UPackage* Package = CreatePackage(CollectionPath);
	UMaterialParameterCollection* Collection = NewObject<UMaterialParameterCollection>(Package, TEXT("MPC_Conditions"), RF_Public | RF_Standalone);
	for (const auto& Scalar : Scalars)
	{
		FCollectionScalarParameter& Parameter = Collection->ScalarParameters.AddDefaulted_GetRef();
		Parameter.ParameterName = Scalar.Key;
		Parameter.DefaultValue = Scalar.Value;
		Parameter.Id = FGuid::NewGuid();
	}
	Collection->PostEditChange();
	FAssetRegistryModule::AssetCreated(Collection);
	Package->MarkPackageDirty();
	// Saved at once: every tile's materials refer to it, whichever tile is built first.
	UEditorLoadingAndSavingUtils::SavePackages({Package}, false);
	return Collection;
}

void EnvGenApplyWeather(const TArray<UPackage*>& Packages)
{
	UMaterialParameterCollection* Collection = EnvGenConditionsCollection();
	for (UPackage* Package : Packages)
	{
		TArray<UObject*> Objects;
		GetObjectsWithPackage(Package, Objects, false);
		for (UObject* Object : Objects)
		{
			UMaterial* Material = Cast<UMaterial>(Object);
			if (!Material || Material->MaterialDomain != MD_Surface || Material->bUseMaterialAttributes
				|| (Material->BlendMode != BLEND_Opaque && Material->BlendMode != BLEND_Masked)
				|| Material->GetShadingModels().IsUnlit())
			{
				continue;
			}
			UMaterialEditorOnlyData* Data = Material->GetEditorOnlyData();
			if (!Data->BaseColor.Expression || Cast<UMaterialExpressionCustom>(Data->BaseColor.Expression) && Data->BaseColor.Expression->Desc == TEXT("EnvGenWeather"))
			{
				continue;
			}
			const auto Make = [&](UClass* Class, int32 Y)
			{
				return UMaterialEditingLibrary::CreateMaterialExpression(Material, Class, 1400, Y);
			};
			const auto Scalar = [&](const TCHAR* Name, int32 Y)
			{
				auto* Parameter = CastChecked<UMaterialExpressionCollectionParameter>(Make(UMaterialExpressionCollectionParameter::StaticClass(), Y));
				Parameter->Collection = Collection;
				Parameter->ParameterName = Name;
				Parameter->ParameterId = Collection->GetParameterId(Name);
				return Parameter;
			};
			auto* Weather = CastChecked<UMaterialExpressionCustom>(Make(UMaterialExpressionCustom::StaticClass(), 0));
			Weather->Desc = TEXT("EnvGenWeather");
			Weather->OutputType = CMOT_Float3;
			Weather->Inputs.Empty();
			FCustomInput& Albedo = Weather->Inputs.AddDefaulted_GetRef();
			Albedo.InputName = TEXT("Albedo");
			Albedo.Input = static_cast<const FExpressionInput&>(Data->BaseColor);
			FCustomInput& Rough = Weather->Inputs.AddDefaulted_GetRef();
			Rough.InputName = TEXT("Rough");
			if (Data->Roughness.Expression)
			{
				Rough.Input = static_cast<const FExpressionInput&>(Data->Roughness);
			}
			else
			{
				auto* Constant = CastChecked<UMaterialExpressionConstant>(Make(UMaterialExpressionConstant::StaticClass(), 100));
				Constant->R = Data->Roughness.UseConstant ? Data->Roughness.Constant : 0.5f;
				Rough.Input.Connect(0, Constant);
			}
			const TPair<const TCHAR*, UMaterialExpression*> Others[] = {
				{TEXT("Wet"), Scalar(TEXT("Wetness"), 200)}, {TEXT("Snow"), Scalar(TEXT("Snow"), 300)},
				{TEXT("Dormant"), Scalar(TEXT("Dormant"), 350)},
				{TEXT("Lush"), Scalar(TEXT("Lush"), 375)},
				{TEXT("N"), Make(UMaterialExpressionVertexNormalWS::StaticClass(), 400)},
				{TEXT("Here"), Make(UMaterialExpressionWorldPosition::StaticClass(), 500)}};
			for (const auto& Other : Others)
			{
				FCustomInput& Input = Weather->Inputs.AddDefaulted_GetRef();
				Input.InputName = Other.Key;
				Input.Input.Connect(0, Other.Value);
			}
			FCustomOutput& Gloss = Weather->AdditionalOutputs.AddDefaulted_GetRef();
			Gloss.OutputName = TEXT("WeatherRough");
			Gloss.OutputType = CMOT_Float1;
			// Ground and the plants on it go dormant in winter; a grass blade holds no puddle.
			const FString Name = Material->GetName();
			const bool bBlade = Name.StartsWith(TEXT("M_GrassBlade"));
			const bool bLiving = bBlade || Name == TEXT("M_Ground") || Name == TEXT("M_FarGround") || Name == TEXT("M_Surround")
				|| Name == TEXT("M_Context") || Name == TEXT("M_Horizon");
			// Dormant: what is green turns to straw, in patches, a little of the green holding on. Wet: a porous
			// surface darkens and its water film is smooth, and where the surface is level water stands in pools a
			// metre or three across that spread as it gets wetter. Snow: lies on what faces up, thin snow in drifts
			// a few metres across with ragged edges; from about two thirds deep it covers everything.
			Weather->Code = FString(TEXT(R"(#define H(q) frac(sin(dot(q,float2(269.5,183.3)))*43758.5453)
#define VN(p,o) { float2 i=floor(p), f=frac(p); f=f*f*(3-2*f); o=lerp(lerp(H(i),H(i+float2(1,0)),f.x),lerp(H(i+float2(0,1)),H(i+float2(1,1)),f.x),f.y); }
float n; VN(Here.xy/420.0,n);
float green=saturate((Albedo.g-max(Albedo.r,Albedo.b))/max(Albedo.g,1e-3)*5.0);
float3 base=Albedo.rgb;
float luma=dot(base,float3(0.3,0.6,0.1));
float tuft; VN(Here.xy/160.0,tuft);
// Growing: the lawn's colours were measured late in the year; in the growing season the same grass is a
// deeper, fuller green, unevenly, and most of the straw in it is hidden by new growth.
// Straw is yellow where soil is brown and clay is red, so it can be told from both: part of it is grown over.
float straw=saturate((Albedo.g-Albedo.b)/max(Albedo.g,1e-3)*2.5-0.6)*saturate((1.32-Albedo.r/max(Albedo.g,1e-3))*8.0);
float growing=max(green,0.75*straw);
base=lerp(base,luma*float3(0.78,1.28,0.36),LIVING*growing*saturate(Lush*(0.55+0.3*tuft)));
base=lerp(base,luma*float3(1.30,1.17,0.80),LIVING*max(green,straw)*saturate(Dormant*(0.75+0.5*tuft)));
float3 colour=base*lerp(1.0,0.62,Wet);
float rough=Rough*lerp(1.0,0.42,Wet);
float a,b; VN(Here.xy/310.0,a); VN(Here.xy/83.0,b);
float lie=a*0.72+b*0.28;
float level=saturate((N.z-0.9925)*300.0);
float cut=lerp(1.02,0.71,Wet);
float pool=POOLS*level*(1-green)*smoothstep(cut,cut+0.035,lie)*step(0.02,Wet);
colour=lerp(colour,colour*0.72,pool);
rough=lerp(rough,0.03,pool);
float d1,d2; VN(Here.xy/130.0,d1); VN(Here.xy/37.0,d2);
float drift=n*0.55+d1*0.30+d2*0.15;
float up=saturate(N.z*2.2-0.7);
float cover=up*smoothstep(drift-0.05,drift+0.05,Snow*1.35-0.02);
#undef VN
#undef H
WeatherRough=lerp(rough,0.78,cover);
return lerp(colour,float3(0.86,0.88,0.92),cover);)")).Replace(TEXT("LIVING"), bLiving ? TEXT("1.0") : TEXT("0.0")).Replace(TEXT("POOLS"), bBlade ? TEXT("0.0") : TEXT("1.0"));
			Weather->RebuildOutputs();
			Data->BaseColor.Connect(0, Weather);
			Data->Roughness.Connect(1, Weather);
			Material->PostEditChange();
			Material->MarkPackageDirty();
		}
	}
}

UMaterialInterface* EnvGenSeasonalLeaf(UMaterialInterface* Leaf)
{
	UMaterialInstanceConstant* Instance = Cast<UMaterialInstanceConstant>(Leaf);
	UMaterial* Master = Leaf ? Leaf->GetMaterial() : nullptr;
	if (!Instance || !Master || !Master->bUseMaterialAttributes)
	{
		return Leaf;
	}
	const FString Folder = TEXT("/Game/EnvGen/Shared/Trees/");
	const FString InstanceName = TEXT("MI_Year2_") + Instance->GetName();
	if (UMaterialInterface* Existing = LoadObject<UMaterialInterface>(nullptr, *(Folder + InstanceName + TEXT(".") + InstanceName), nullptr, LOAD_NoWarn | LOAD_Quiet))
	{
		return Existing;
	}
	TArray<UPackage*> Created;
	const FString MasterName = TEXT("M_Year2_") + Master->GetName();
	UMaterial* Seasonal = LoadObject<UMaterial>(nullptr, *(Folder + MasterName + TEXT(".") + MasterName), nullptr, LOAD_NoWarn | LOAD_Quiet);
	if (!Seasonal)
	{
		UPackage* Package = CreatePackage(*(Folder + MasterName));
		Seasonal = DuplicateObject<UMaterial>(Master, Package, *MasterName);
		Seasonal->SetFlags(RF_Public | RF_Standalone);
		UMaterialParameterCollection* Collection = EnvGenConditionsCollection();
		UMaterialEditorOnlyData* Data = Seasonal->GetEditorOnlyData();
		const auto Make = [&](UClass* Class, int32 Y) { return UMaterialEditingLibrary::CreateMaterialExpression(Seasonal, Class, 2600, Y); };
		auto* Get = CastChecked<UMaterialExpressionGetMaterialAttributes>(Make(UMaterialExpressionGetMaterialAttributes::StaticClass(), 0));
		Get->MaterialAttributes = Data->MaterialAttributes;
		const int32 ColourOut = Get->CreateOrGetOutputAttribute(MP_BaseColor);
		const int32 MaskOut = Get->CreateOrGetOutputAttribute(MP_OpacityMask);
		const auto Scalar = [&](const TCHAR* Name, int32 Y)
		{
			auto* Parameter = CastChecked<UMaterialExpressionCollectionParameter>(Make(UMaterialExpressionCollectionParameter::StaticClass(), Y));
			Parameter->Collection = Collection;
			Parameter->ParameterName = Name;
			Parameter->ParameterId = Collection->GetParameterId(Name);
			return Parameter;
		};
		auto* Year = CastChecked<UMaterialExpressionCustom>(Make(UMaterialExpressionCustom::StaticClass(), 200));
		Year->Desc = TEXT("EnvGenSeasons");
		Year->OutputType = CMOT_Float3;
		Year->Inputs.Empty();
		const auto Input = [&](const TCHAR* Name, UMaterialExpression* From, int32 Output)
		{
			FCustomInput& In = Year->Inputs.AddDefaulted_GetRef();
			In.InputName = Name;
			In.Input.Connect(Output, From);
		};
		Input(TEXT("Colour"), Get, ColourOut);
		Input(TEXT("Mask"), Get, MaskOut);
		Input(TEXT("Leaf"), Scalar(TEXT("Leaf"), 300), 0);
		Input(TEXT("Autumn"), Scalar(TEXT("Autumn"), 400), 0);
		Input(TEXT("Here"), Make(UMaterialExpressionWorldPosition::StaticClass(), 500), 0);
		FCustomOutput& Kept = Year->AdditionalOutputs.AddDefaulted_GetRef();
		Kept.OutputName = TEXT("Kept");
		Kept.OutputType = CMOT_Float1;
		// Each tree turns at its own time and to its own colour; each spray of leaves falls at its own time.
		// A crown is never quite empty or quite uniform on the way. A fallen leaf is cut out, but far off the
		// engine draws a crown as blocks that cannot be cut: there it takes the colour of twigs, the grey-brown
		// haze a bare crown is at that distance.
		Year->Code = TEXT(R"(#define H(q) frac(sin(dot(q,float3(127.1,311.7,74.7)))*43758.5453)
float tree=H(float3(floor(Here.xy/700.0),3.0));
float spray=H(floor(Here/28.0));
float turn=saturate((Autumn*1.5-tree*0.5)*2.0-spray*0.6);
float luma=dot(Colour.rgb,float3(0.3,0.6,0.1));
float3 warm=tree<0.4?float3(0.62,0.40,0.05):(tree<0.75?float3(0.56,0.21,0.04):float3(0.34,0.09,0.035));
warm=lerp(warm,float3(0.30,0.19,0.09),saturate(turn*1.6-1.0+spray*0.4));
float3 colour=lerp(Colour.rgb,warm*(0.35+luma*4.0),turn);
float keep=step(spray*0.8+tree*0.2,Leaf*1.02-0.01);
colour=lerp(float3(0.115,0.095,0.075)*(0.7+luma*3.0),colour,keep);
#undef H
Kept=saturate(Mask)*keep;
return colour;)");
		Year->RebuildOutputs();
		auto* Set = CastChecked<UMaterialExpressionSetMaterialAttributes>(Make(UMaterialExpressionSetMaterialAttributes::StaticClass(), 100));
		Set->Inputs[0].Connect(0, Get);
		Set->ConnectInputAttribute(MP_BaseColor, Year, 0);
		Set->ConnectInputAttribute(MP_OpacityMask, Year, 1);
		Data->MaterialAttributes.Connect(0, Set);
		Seasonal->PostEditChange();
		FAssetRegistryModule::AssetCreated(Seasonal);
		Package->MarkPackageDirty();
		Created.Add(Package);
	}
	UPackage* Package = CreatePackage(*(Folder + InstanceName));
	UMaterialInstanceConstant* Copy = DuplicateObject<UMaterialInstanceConstant>(Instance, Package, *InstanceName);
	Copy->SetFlags(RF_Public | RF_Standalone);
	Copy->SetParentEditorOnly(Seasonal);
	// The engine's leaves are solid geometry drawn opaque; a leaf that has fallen has to be cut out.
	Copy->BasePropertyOverrides.bOverride_BlendMode = true;
	Copy->BasePropertyOverrides.BlendMode = BLEND_Masked;
	Copy->BasePropertyOverrides.bOverride_OpacityMaskClipValue = true;
	Copy->BasePropertyOverrides.OpacityMaskClipValue = 0.333f;
	Copy->PostEditChange();
	FAssetRegistryModule::AssetCreated(Copy);
	Package->MarkPackageDirty();
	Created.Add(Package);
	// Saved at once, like the collection: every tile's trees refer to them, whichever tile is built first.
	UEditorLoadingAndSavingUtils::SavePackages(Created, false);
	return Copy;
}

namespace
{
	// The air round the viewer that holds precipitation, and how many streaks and flakes share it.
	const FVector3f PrecipitationBoxCm(3000, 3000, 2400);
	const int32 PrecipitationCount = 70000;

	UMaterial* PrecipitationMaterial(TArray<UPackage*>& Created)
	{
		const TCHAR* Path = TEXT("/Game/EnvGen/Shared/Weather/M_Precipitation3");
		if (UMaterial* Existing = LoadObject<UMaterial>(nullptr, *(FString(Path) + TEXT(".M_Precipitation3")), nullptr, LOAD_NoWarn | LOAD_Quiet))
		{
			return Existing;
		}
		UPackage* Package = CreatePackage(Path);
		UMaterial* Material = NewObject<UMaterial>(Package, TEXT("M_Precipitation3"), RF_Public | RF_Standalone);
		Material->BlendMode = BLEND_Translucent;
		Material->TwoSided = true;
		Material->TranslucencyLightingMode = TLM_VolumetricNonDirectional;
		UMaterialParameterCollection* Collection = EnvGenConditionsCollection();
		const auto Make = [&](UClass* Class, int32 Y) { return UMaterialEditingLibrary::CreateMaterialExpression(Material, Class, -600, Y); };
		const auto Scalar = [&](const TCHAR* Name, int32 Y)
		{
			auto* Parameter = CastChecked<UMaterialExpressionCollectionParameter>(Make(UMaterialExpressionCollectionParameter::StaticClass(), Y));
			Parameter->Collection = Collection;
			Parameter->ParameterName = Name;
			Parameter->ParameterId = Collection->GetParameterId(Name);
			return Parameter;
		};
		const auto Coordinate = [&](int32 Index, int32 Y)
		{
			auto* Node = CastChecked<UMaterialExpressionTextureCoordinate>(Make(UMaterialExpressionTextureCoordinate::StaticClass(), Y));
			Node->CoordinateIndex = Index;
			return Node;
		};
		UMaterialExpression* Corner = Coordinate(0, 0);
		UMaterialExpression* SeedA = Coordinate(1, 100);
		UMaterialExpression* SeedB = Coordinate(2, 200);
		UMaterialExpression* Camera = Make(UMaterialExpressionCameraPositionWS::StaticClass(), 300);
		UMaterialExpression* Here = Make(UMaterialExpressionWorldPosition::StaticClass(), 400);
		CastChecked<UMaterialExpressionWorldPosition>(Here)->WorldPositionShaderOffset = WPT_ExcludeAllShaderOffsets;
		const auto Custom = [&](int32 Y, ECustomMaterialOutputType Type, std::initializer_list<TPair<const TCHAR*, UMaterialExpression*>> Inputs, const TCHAR* Code)
		{
			auto* Node = CastChecked<UMaterialExpressionCustom>(Make(UMaterialExpressionCustom::StaticClass(), Y));
			Node->OutputType = Type;
			Node->Inputs.Empty();
			for (const auto& Pair : Inputs)
			{
				FCustomInput& Input = Node->Inputs.AddDefaulted_GetRef();
				Input.InputName = Pair.Key;
				Input.Input.Connect(0, Pair.Value);
			}
			Node->Code = Code;
			return Node;
		};
		// A streak or flake is one quad. Its seed places it in a box of air that wraps round the camera, so it
		// is always raining where you are and nowhere else; it falls, drifts with the wind, and faces the viewer.
		const FString Box = FString::Printf(TEXT("float3 Box=float3(%.1f,%.1f,%.1f);\n"), PrecipitationBoxCm.X, PrecipitationBoxCm.Y, PrecipitationBoxCm.Z);
		UMaterialExpressionCustom* Offset = Custom(600, CMOT_Float3,
			{{TEXT("Corner"), Corner}, {TEXT("SeedA"), SeedA}, {TEXT("SeedB"), SeedB}, {TEXT("Cam"), Camera}, {TEXT("Here"), Here},
			 {TEXT("T"), Make(UMaterialExpressionTime::StaticClass(), 500)}, {TEXT("Rain"), Scalar(TEXT("Rainfall"), 520)},
			 {TEXT("Snow"), Scalar(TEXT("Snowfall"), 540)}, {TEXT("WindX"), Scalar(TEXT("WindDirX"), 560)},
			 {TEXT("WindY"), Scalar(TEXT("WindDirY"), 580)}, {TEXT("WindSpeed"), Scalar(TEXT("WindSpeed"), 590)}},
			*(Box + TEXT(R"(float snow=step(0.5,SeedB.y);
float rnd=frac(SeedB.y*2.0);
float alive=step(rnd*0.98+0.01,snow>0.5?Snow:Rain);
float3 wind=float3(WindX,WindY,0)*WindSpeed*100.0*(snow>0.5?0.8:0.3);
float3 vel=wind+float3(0,0,-(snow>0.5?130.0:850.0)*(0.8+0.4*rnd));
float3 p=float3(SeedA.x,SeedA.y,SeedB.x)*Box+vel*T;
if(snow>0.5) p.xy+=sin(T*1.3+rnd*40.0+float2(0,1.7))*22.0;
float3 rel=frac((p-Cam)/Box+0.5)-0.5;
float3 centre=Cam+rel*Box;
float3 toCam=normalize(Cam-centre);
float3 along=snow>0.5?float3(0,0,1):normalize(vel);
float3 across=normalize(cross(along,toCam)+1e-5);
float2 size=snow>0.5?float2(1.3,1.3)*(0.6+0.8*rnd):float2(0.7,42.0);
float3 at=centre+(across*(Corner.x-0.5)*size.x+along*(Corner.y-0.5)*size.y)*alive;
return at-Here;)")));
		UMaterialExpressionCustom* Colour = Custom(800, CMOT_Float3, {{TEXT("SeedB"), SeedB}},
			TEXT("return step(0.5,SeedB.y)>0.5?float3(0.92,0.93,0.95):float3(0.62,0.66,0.70);"));
		UMaterialExpressionCustom* Opacity = Custom(900, CMOT_Float1,
			{{TEXT("Corner"), Corner}, {TEXT("SeedB"), SeedB}, {TEXT("Cam"), Camera}, {TEXT("Pixel"), Make(UMaterialExpressionWorldPosition::StaticClass(), 950)}},
			*(Box + TEXT(R"(float snow=step(0.5,SeedB.y);
float2 c=abs(Corner-0.5)*2.0;
float shape=snow>0.5?saturate(1.0-dot(c,c)):saturate(1.0-c.x)*saturate(1.0-c.y*c.y);
float3 away=abs(Pixel-Cam)/(Box*0.5);
float edge=1.0-smoothstep(0.7,1.0,max(away.x,max(away.y,away.z)));
float nearby=smoothstep(snow>0.5?60.0:20.0,snow>0.5?350.0:80.0,distance(Pixel,Cam));
return shape*edge*nearby*(snow>0.5?0.95:0.5);)")));
		UMaterialEditorOnlyData* Data = Material->GetEditorOnlyData();
		Data->BaseColor.Connect(0, Colour);
		Data->Opacity.Connect(0, Opacity);
		Data->WorldPositionOffset.Connect(0, Offset);
		Data->Roughness.Constant = 0.3f;
		Data->Roughness.UseConstant = true;
		Material->PostEditChange();
		FAssetRegistryModule::AssetCreated(Material);
		Package->MarkPackageDirty();
		Created.Add(Package);
		return Material;
	}

	UStaticMesh* PrecipitationMesh(UMaterial* Material, TArray<UPackage*>& Created)
	{
		const TCHAR* Path = TEXT("/Game/EnvGen/Shared/Weather/SM_Precipitation32");
		if (UStaticMesh* Existing = LoadObject<UStaticMesh>(nullptr, *(FString(Path) + TEXT(".SM_Precipitation32")), nullptr, LOAD_NoWarn | LOAD_Quiet))
		{
			return Existing;
		}
		FMeshDescription Description;
		FStaticMeshAttributes Attributes(Description);
		Attributes.Register();
		auto Positions = Attributes.GetVertexPositions();
		auto Normals = Attributes.GetVertexInstanceNormals();
		auto UVs = Attributes.GetVertexInstanceUVs();
		UVs.SetNumChannels(3);
		const FPolygonGroupID Group = Description.CreatePolygonGroup();
		Attributes.GetPolygonGroupMaterialSlotNames()[Group] = TEXT("Precipitation");
		FRandomStream Random(20261222);
		for (int32 Index = 0; Index < PrecipitationCount; ++Index)
		{
			// Half are rain and half snow; the second seed's upper half marks snow, and its fraction is the
			// rank at which this one appears as the fall gets heavier.
			const FVector2f SeedA(Random.FRand(), Random.FRand());
			const FVector2f SeedB(Random.FRand(), (Index % 2 ? 0.5f : 0.0f) + Random.FRand() * 0.499f);
			const FVector3f Centre = (FVector3f(SeedA.X, SeedA.Y, SeedB.X) - FVector3f(0.5f)) * PrecipitationBoxCm;
			FVertexInstanceID Corners[4];
			for (int32 Corner = 0; Corner < 4; ++Corner)
			{
				const FVector2f At(float(Corner & 1), float(Corner >> 1));
				const FVertexID Vertex = Description.CreateVertex();
				Positions[Vertex] = Centre + FVector3f(At.X - 0.5f, 0, At.Y - 0.5f);
				Corners[Corner] = Description.CreateVertexInstance(Vertex);
				Normals[Corners[Corner]] = FVector3f(0, 0, 1);
				UVs.Set(Corners[Corner], 0, At);
				UVs.Set(Corners[Corner], 1, SeedA);
				UVs.Set(Corners[Corner], 2, SeedB);
			}
			Description.CreatePolygon(Group, {Corners[0], Corners[1], Corners[3]});
			Description.CreatePolygon(Group, {Corners[0], Corners[3], Corners[2]});
		}
		UPackage* Package = CreatePackage(Path);
		UStaticMesh* Mesh = NewObject<UStaticMesh>(Package, TEXT("SM_Precipitation32"), RF_Public | RF_Standalone);
		Mesh->GetStaticMaterials().Add(FStaticMaterial(Material, TEXT("Precipitation")));
		Mesh->GetNaniteSettings().bEnabled = false;
		Mesh->SetNumSourceModels(1);
		FMeshBuildSettings& Settings = Mesh->GetSourceModel(0).BuildSettings;
		Settings.bRecomputeNormals = false;
		Settings.bRecomputeTangents = false;
		Settings.bRemoveDegenerates = false;
		Settings.bGenerateLightmapUVs = false;
		Settings.DistanceFieldResolutionScale = 0;
		UStaticMesh::FBuildMeshDescriptionsParams Params;
		Params.bFastBuild = false;
		Params.bBuildSimpleCollision = false;
		Mesh->BuildFromMeshDescriptions({&Description}, Params);
		// The quads move to wherever the camera is: never cull them by where they were authored.
		Mesh->SetPositiveBoundsExtension(FVector(2.0e7));
		Mesh->SetNegativeBoundsExtension(FVector(2.0e7));
		Mesh->CalculateExtendedBounds();
		FStaticMeshCompilingManager::Get().FinishCompilation({Mesh});
		FAssetRegistryModule::AssetCreated(Mesh);
		Package->MarkPackageDirty();
		Created.Add(Package);
		return Mesh;
	}
}

void EnvGenAddPrecipitation(UWorld* World)
{
	TArray<UPackage*> Created;
	UStaticMesh* Mesh = PrecipitationMesh(PrecipitationMaterial(Created), Created);
	if (Created.Num())
	{
		UEditorLoadingAndSavingUtils::SavePackages(Created, false);
	}
	AStaticMeshActor* Actor = World->SpawnActor<AStaticMeshActor>();
	Actor->SetActorLabel(TEXT("EnvGenPrecipitation"));
	UStaticMeshComponent* Component = Actor->GetStaticMeshComponent();
	Component->SetMobility(EComponentMobility::Static);
	Component->SetStaticMesh(Mesh);
	Component->SetCollisionEnabled(ECollisionEnabled::NoCollision);
	Component->SetCastShadow(false);
	Component->bAffectDistanceFieldLighting = false;
	Component->bAffectDynamicIndirectLighting = false;
	Component->bReceivesDecals = false;
	Component->SetGenerateOverlapEvents(false);
}
