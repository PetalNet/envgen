#include "EnvGenWeather.h"

#include "AssetRegistry/AssetRegistryModule.h"
#include "FileHelpers.h"
#include "MaterialEditingLibrary.h"
#include "Materials/Material.h"
#include "Materials/MaterialExpressionCollectionParameter.h"
#include "Materials/MaterialExpressionConstant.h"
#include "Materials/MaterialExpressionCustom.h"
#include "Materials/MaterialExpressionVertexNormalWS.h"
#include "Materials/MaterialExpressionWorldPosition.h"
#include "Materials/MaterialParameterCollection.h"
#include "UObject/Package.h"

namespace
{
	const TCHAR* CollectionPath = TEXT("/Game/EnvGen/Shared/MPC_Conditions");
	// What AEnvGenEnvironment writes. Defaults are a dry summer day with no wind.
	const TPair<const TCHAR*, float> Scalars[] = {
		{TEXT("Season"), 0.5f}, {TEXT("Wetness"), 0.f}, {TEXT("Snow"), 0.f}, {TEXT("WindSpeed"), 0.f},
		{TEXT("WindDirX"), 1.f}, {TEXT("WindDirY"), 0.f}, {TEXT("Daylight"), 1.f}};
}

UMaterialParameterCollection* EnvGenConditionsCollection()
{
	const FString ObjectPath = FString(CollectionPath) + TEXT(".MPC_Conditions");
	if (UMaterialParameterCollection* Existing = LoadObject<UMaterialParameterCollection>(nullptr, *ObjectPath, nullptr, LOAD_NoWarn | LOAD_Quiet))
	{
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
