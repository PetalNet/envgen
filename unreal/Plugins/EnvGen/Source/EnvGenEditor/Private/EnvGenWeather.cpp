#include "EnvGenWeather.h"

#include "AssetRegistry/AssetRegistryModule.h"
#include "FileHelpers.h"
#include "MaterialEditingLibrary.h"
#include "Materials/Material.h"
#include "Materials/MaterialExpressionCollectionParameter.h"
#include "Materials/MaterialExpressionConstant.h"
#include "Materials/MaterialExpressionCustom.h"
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
		{TEXT("Season"), 0.5f}, {TEXT("Leaf"), 1.f}, {TEXT("Autumn"), 0.f}, {TEXT("Wetness"), 0.f}, {TEXT("Snow"), 0.f}, {TEXT("WindSpeed"), 0.f},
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
			// Wet: a porous surface darkens and its water film is smooth. Snow: lies on what faces up, in drifts
			// a few metres across that close as it deepens.
			Weather->Code = TEXT(R"(float3 colour=Albedo.rgb*lerp(1.0,0.62,Wet);
float rough=Rough*lerp(1.0,0.42,Wet);
float2 p=Here.xy/420.0; float2 i=floor(p), f=frac(p); f=f*f*(3-2*f);
#define H(q) frac(sin(dot(q,float2(269.5,183.3)))*43758.5453)
float n=lerp(lerp(H(i),H(i+float2(1,0)),f.x),lerp(H(i+float2(0,1)),H(i+float2(1,1)),f.x),f.y);
#undef H
float up=saturate(N.z*2.2-0.7);
float cover=up*smoothstep(n*0.6,n*0.6+0.4,Snow-0.001);
WeatherRough=lerp(rough,0.78,cover);
return lerp(colour,float3(0.86,0.88,0.92),cover);)");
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
	const FString InstanceName = TEXT("MI_Seasons_") + Instance->GetName();
	if (UMaterialInterface* Existing = LoadObject<UMaterialInterface>(nullptr, *(Folder + InstanceName + TEXT(".") + InstanceName), nullptr, LOAD_NoWarn | LOAD_Quiet))
	{
		return Existing;
	}
	TArray<UPackage*> Created;
	const FString MasterName = TEXT("M_Seasons_") + Master->GetName();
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
		// A crown is never quite empty or quite uniform on the way.
		Year->Code = TEXT(R"(#define H(q) frac(sin(dot(q,float3(127.1,311.7,74.7)))*43758.5453)
float tree=H(float3(floor(Here.xy/700.0),3.0));
float spray=H(floor(Here/28.0));
float turn=saturate((Autumn*1.5-tree*0.5)*2.0-spray*0.6);
float luma=dot(Colour.rgb,float3(0.3,0.6,0.1));
float3 warm=tree<0.4?float3(0.62,0.40,0.05):(tree<0.75?float3(0.56,0.21,0.04):float3(0.34,0.09,0.035));
warm=lerp(warm,float3(0.30,0.19,0.09),saturate(turn*1.6-1.0+spray*0.4));
float3 colour=lerp(Colour.rgb,warm*(0.35+luma*4.0),turn);
float keep=step(spray*0.8+tree*0.2,Leaf*1.02-0.01);
#undef H
Kept=Mask*keep;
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
	Copy->PostEditChange();
	FAssetRegistryModule::AssetCreated(Copy);
	Package->MarkPackageDirty();
	Created.Add(Package);
	// Saved at once, like the collection: every tile's trees refer to them, whichever tile is built first.
	UEditorLoadingAndSavingUtils::SavePackages(Created, false);
	return Copy;
}
