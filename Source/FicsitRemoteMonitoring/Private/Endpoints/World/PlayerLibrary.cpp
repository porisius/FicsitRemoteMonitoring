#include "Endpoints/World/PlayerLibrary.h"

#include "FGCharacterPlayer.h"
#include "FGCreatureSubsystem.h"
#include "FGSporeFlower.h"
#include "FicsitRemoteMonitoring.h"
#include "RemoteMonitoringLibrary.h"
#include "Equipment/FGBuildGun.h"
#include "Equipment/FGEquipment.h"
#include "Equipment/FGHoverPack.h"
#include "Kismet/GameplayStatics.h"
#include "Resources/FGEquipmentDescriptor.h"

TArray<TSharedPtr<FJsonValue>> UPlayerLibrary::GetEquipmentJSON(const AFGCharacterPlayer* PlayerCharacter) {

	static const TPair<EEquipmentSlot, const TCHAR*> Slots[] = {
		{ EEquipmentSlot::ES_ARMS, TEXT("Arms") },
		{ EEquipmentSlot::ES_BACK, TEXT("Back") },
		{ EEquipmentSlot::ES_LEGS, TEXT("Legs") },
		{ EEquipmentSlot::ES_HEAD, TEXT("Head") },
		{ EEquipmentSlot::ES_BODY, TEXT("Body") },
	};

	TArray<TSharedPtr<FJsonValue>> JEquipmentArray;

	for (const TPair<EEquipmentSlot, const TCHAR*>& Slot : Slots) {
		AFGEquipment* Equipment = PlayerCharacter->GetEquipmentInSlot(Slot.Key);
		if (!IsValid(Equipment)) continue;

		FString Name = Equipment->GetClass()->GetName();
		FString ClassName = Name;

		// The build gun has no item and takes over the arms slot, so only use the slot's item if it is this equipment
		const TSubclassOf<UFGItemDescriptor> ItemClass = PlayerCharacter->GetActiveEquipmentItem(Slot.Key).GetItemClass();
		if (IsValid(ItemClass) && ItemClass->IsChildOf(UFGEquipmentDescriptor::StaticClass())
			&& UFGEquipmentDescriptor::GetEquipmentClass(ItemClass) == Equipment->GetClass()) {
			Name = UFGItemDescriptor::GetItemName(ItemClass).ToString();
			ClassName = ItemClass->GetName();
		}
		else if (Equipment->IsA<AFGBuildGun>()) {
			Name = TEXT("Build Gun");
		}

		TSharedPtr<FJsonObject> JEquipment = MakeShared<FJsonObject>();
		JEquipment->Values.Add("Slot", MakeShared<FJsonValueString>(Slot.Value));
		JEquipment->Values.Add("Name", MakeShared<FJsonValueString>(Name));
		JEquipment->Values.Add("ClassName", MakeShared<FJsonValueString>(ClassName));

		// A hoverpack draws power whenever it is connected, hovering or not, so report both
		if (const AFGHoverPack* HoverPack = Cast<AFGHoverPack>(Equipment)) {
			JEquipment->Values.Add("Active", MakeShared<FJsonValueBoolean>(HoverPack->IsHoverActive()));
			JEquipment->Values.Add("PowerInfo", MakeShared<FJsonValueObject>(getPowerConsumptionJSON(HoverPack->mPowerInfo)));
		}

		JEquipmentArray.Add(MakeShared<FJsonValueObject>(JEquipment));
	}

	return JEquipmentArray;
}

void UPlayerLibrary::getPlayer(UObject* WorldContext, FRequestData RequestData, TArray<TSharedPtr<FJsonValue>>& OutJsonArray) {

	TArray<AActor*> FoundActors;

	UGameplayStatics::GetAllActorsOfClass(WorldContext->GetWorld(), AFGCharacterPlayer::StaticClass(), FoundActors);
	for (AActor* Player : FoundActors) {
		AFGCharacterPlayer* PlayerCharacter = Cast<AFGCharacterPlayer>(Player);
		if (!IsValid(PlayerCharacter)) continue;

		TSharedPtr<FJsonObject> JPlayer = CreateBaseJsonObject(Player);

		// get player inventory
		TMap<TSubclassOf<UFGItemDescriptor>, int32> PlayerInventory = GetGroupedInventoryItems(PlayerCharacter->GetInventory());

		const UFGHealthComponent* HealthComponent = PlayerCharacter->GetHealthComponent();
		const bool bHasHealth = IsValid(HealthComponent);

		//TODO: Find way to get player's name when they are offline
		FString PlayerName = GetPlayerName(PlayerCharacter);

		JPlayer->Values.Add("Name", MakeShared<FJsonValueString>(PlayerName));
		JPlayer->Values.Add("ClassName", MakeShared<FJsonValueString>(Player->GetClass()->GetName()));
		// The character's own pitch is always 0 (it only turns left/right), so use where the player is looking:
		// -90 (straight down) to 90 (straight up)
		TSharedPtr<FJsonObject> JLocation = getActorJSON(Player);
		JLocation->Values.Add("pitch", MakeShared<FJsonValueNumber>(FRotator::NormalizeAxis(PlayerCharacter->GetViewRotation().Pitch)));
		JPlayer->Values.Add("location", MakeShared<FJsonValueObject>(JLocation));
		//JPlayer->Values.Add("PlayerID", MakeShared<FJsonValueString>(PlayerState->GetUserID()));
		JPlayer->Values.Add("Speed", MakeShared<FJsonValueNumber>(PlayerCharacter->GetVelocity().Length() * 0.036));
		JPlayer->Values.Add("Online", MakeShared<FJsonValueBoolean>(PlayerCharacter->IsPlayerOnline()));
		JPlayer->Values.Add("PlayerHP", MakeShared<FJsonValueNumber>(bHasHealth ? HealthComponent->GetCurrentHealth() : 0.0f));
		JPlayer->Values.Add("Dead", MakeShared<FJsonValueBoolean>(bHasHealth && HealthComponent->IsDead()));
		JPlayer->Values.Add("Inventory", MakeShared<FJsonValueArray>(GetInventoryJSON(PlayerInventory)));
		JPlayer->Values.Add("Equipment", MakeShared<FJsonValueArray>(GetEquipmentJSON(PlayerCharacter)));
		JPlayer->Values.Add("features", MakeShared<FJsonValueObject>(getActorFeaturesJSON(Player, PlayerName, "Player")));

		OutJsonArray.Add(MakeShared<FJsonValueObject>(JPlayer));
	};
};

void UPlayerLibrary::getDoggo(UObject* WorldContext, FRequestData RequestData, TArray<TSharedPtr<FJsonValue>>& OutJsonArray) {

	UClass* DoggoClass = LoadObject<UClass>(nullptr, TEXT("/Game/FactoryGame/Character/Creature/Wildlife/SpaceRabbit/Char_SpaceRabbit.Char_SpaceRabbit_C"));
	TArray<AActor*> FoundActors;

	UGameplayStatics::GetAllActorsOfClass(WorldContext->GetWorld(), DoggoClass, FoundActors);
	for (AActor* Doggo : FoundActors) {
		TSharedPtr<FJsonObject> JDoggo = CreateBaseJsonObject(Doggo);

		AFicsitRemoteMonitoring* ModSubsystem = AFicsitRemoteMonitoring::Get(WorldContext->GetWorld());
		fgcheck(ModSubsystem);

		FString DisplayName;

		// get doggo inventory and display name
		TArray<FInventoryStack> InventoryStacks;
		ModSubsystem->GetDoggoInfo_BIE(Doggo, DisplayName, InventoryStacks);
		TMap<TSubclassOf<UFGItemDescriptor>, int32> DoggoInventory = GetGroupedInventoryItems(InventoryStacks);

		JDoggo->Values.Add("Name", MakeShared<FJsonValueString>(DisplayName));
		JDoggo->Values.Add("ClassName", MakeShared<FJsonValueString>(UKismetSystemLibrary::GetClassDisplayName(Doggo->GetClass())));
		JDoggo->Values.Add("location", MakeShared<FJsonValueObject>(getActorJSON(Doggo)));
		JDoggo->Values.Add("Inventory", MakeShared<FJsonValueArray>(GetInventoryJSON(DoggoInventory)));
		JDoggo->Values.Add("features", MakeShared<FJsonValueObject>(getActorFeaturesJSON(Doggo, DisplayName, TEXT("Lizard Doggo"))));

		OutJsonArray.Add(MakeShared<FJsonValueObject>(JDoggo));
	};
};

void UPlayerLibrary::getCreatures(UObject* WorldContext, FRequestData RequestData, TArray<TSharedPtr<FJsonValue>>& OutJsonArray) {

	AFGCreatureSubsystem* CreatureSubsystem = AFGCreatureSubsystem::Get(WorldContext->GetWorld());
	TArray<AFGCreature*> Creatures = CreatureSubsystem->GetAllCreatures();
	
	for (AFGCreature* Creature : Creatures) {

		TSharedPtr<FJsonObject> JCreature = CreateBaseJsonObject(Creature);
		FString ClassName = UKismetSystemLibrary::GetClassDisplayName(Creature->GetClass());
		
		TSharedPtr<FJsonObject> JRoaming = MakeShared<FJsonObject>();
		JRoaming->SetNumberField("MinRoaming", Creature->GetRoamingDistance().Min);
		JRoaming->SetNumberField("MaxRoaming", Creature->GetRoamingDistance().Max);
		
		JCreature->SetStringField("ClassName", ClassName);
		JCreature->SetObjectField("Roaming", JRoaming);
		JCreature->SetNumberField("SpawnDistance", Creature->GetSpawnDistance());
		JCreature->SetStringField("State", StaticEnum<ECreatureState>()->GetNameStringByValue((int64)Creature->GetCurrentBehaviorState()));
		JCreature->SetObjectField("location", getActorJSON(Creature));
		JCreature->SetObjectField("features", getActorFeaturesJSON(Creature, ClassName, ClassName));

		OutJsonArray.Add(MakeShared<FJsonValueObject>(JCreature));
	};
};