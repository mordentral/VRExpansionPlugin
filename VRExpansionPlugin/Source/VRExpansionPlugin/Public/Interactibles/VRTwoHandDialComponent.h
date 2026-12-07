// Fill out your copyright notice in the Description page of Project Settings.

#pragma once

#include "CoreMinimal.h"
#include "Interactibles/VRDialComponent.h"
#include "VRTwoHandDialComponent.generated.h"

class UGripMotionControllerComponent;

// How the movement of more than one holding hand is combined into the dial rotation
UENUM(BlueprintType)
enum class EVRTwoHandDialBlendMode : uint8
{
	// The dial turns by the average of the holding hands movement
	Average,
	// The dial turns by whichever holding hand moved the most this frame
	LargestMovement
};

// Tracking information for a hand that is holding a two hand dial
USTRUCT(BlueprintType, Category = "VRExpansionLibrary")
struct VREXPANSIONPLUGIN_API FVRTwoHandDialHand
{
	GENERATED_BODY()
public:

	UPROPERTY(BlueprintReadOnly, Category = "VRTwoHandDialComponent")
		FBPGripPair HoldingGrip;

	// The grip slot (mesh socket or hand socket component) this hand is holding, None if free gripped
	UPROPERTY(BlueprintReadOnly, Category = "VRTwoHandDialComponent")
		FName SlotName;

	// Hand angle around the dial axis last frame
	float LastGripRot;

	// Hand angle and dial angle that the limit check measures from, moved up every frame that the dial is not on a limit
	float LimitBaseGripRot;
	float LimitBaseRotBackEnd;

	// Hand rotation last frame, for bDialUseDirectHandRotation
	FRotator LastRotation;

	// Grip location in dial space, for the break distance
	FVector InitialDropLocation;

	// Set once OnGrip has filled in the values above
	bool bInitialized;

	FVRTwoHandDialHand() :
		LastGripRot(0.f),
		LimitBaseGripRot(0.f),
		LimitBaseRotBackEnd(0.f),
		LastRotation(FRotator::ZeroRotator),
		InitialDropLocation(FVector::ZeroVector),
		bInitialized(false)
	{}

	FORCEINLINE bool operator==(const FBPGripPair& Other) const
	{
		return HoldingGrip == Other;
	}
};

/**
* A dial that more than one hand can hold and turn at once, like a steering wheel or valve wheel.
* Uses all of the dial settings (limits, rollover, snapping, lerp back on release, events).
* Each hand is tracked around the dial axis on its own and the hands are combined once per frame.
*/
UCLASS(Blueprintable, meta = (BlueprintSpawnableComponent), ClassGroup = (VRExpansionPlugin))
class VREXPANSIONPLUGIN_API UVRTwoHandDialComponent : public UVRDialComponent
{
	GENERATED_BODY()

public:
	UVRTwoHandDialComponent(const FObjectInitializer& ObjectInitializer);

	// How many hands can hold the dial at once
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "VRTwoHandDialComponent", meta = (ClampMin = "1", UIMin = "1"))
		int32 MaxHoldingHands;

	// How the holding hands movement is combined
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "VRTwoHandDialComponent")
		EVRTwoHandDialBlendMode HandBlendMode;

	// If true, once held only hands belonging to the same owner can grip it as well.
	// The dial moves client side, so two players turning it at once would fight each other.
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "VRTwoHandDialComponent")
		bool bOnlyAllowSameOwnerHands;

	// If true, a grip slot (mesh socket or hand socket component) held by one hand is skipped when another hand looks for a slot
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "VRTwoHandDialComponent")
		bool bKeepHandsOnSeparateSlots;

	// The hands currently holding the dial, in the order that they gripped it
	UPROPERTY(BlueprintReadOnly, Category = "VRTwoHandDialComponent")
		TArray<FVRTwoHandDialHand> HoldingHands;

	// Returns how many hands are currently holding the dial
	UFUNCTION(BlueprintPure, Category = "VRTwoHandDialComponent")
		int32 GetNumHoldingHands() const { return HoldingHands.Num(); }

	// Grip interface setup

	// Set up as deny instead of allow so that default allows for gripping
	// The GripInitiator is not guaranteed to be valid, check it for validity
	bool DenyGripping_Implementation(UGripMotionControllerComponent* GripInitiator = nullptr) override;

	// Check if an object allows multiple grips at one time
	bool AllowsMultipleGrips_Implementation() override;

	// Get grip slot in range, skips the slots that the other hands are holding
	void ClosestGripSlotInRange_Implementation(FVector WorldLocation, bool bSecondarySlot, bool& bHadSlotInRange, FTransform& SlotWorldTransform, FName& SlotName, UGripMotionControllerComponent* CallingController = nullptr, FName OverridePrefix = NAME_None) override;

	// Returns if the object is held and if so, which controllers are holding it
	void IsHeld_Implementation(TArray<FBPGripPair>& CurHoldingControllers, bool& bCurIsHeld) override;

	// Sets is held, used by the plugin
	void SetHeld_Implementation(UGripMotionControllerComponent* NewHoldingController, uint8 GripID, bool bNewIsHeld) override;

	// Events //

	// Event triggered each tick on the interfaced object when gripped, moves the dial from all of the holding hands
	void TickGrip_Implementation(UGripMotionControllerComponent* GrippingController, const FBPActorGripInformation& GripInformation, float DeltaTime) override;

	// Event triggered on the interfaced object when gripped
	void OnGrip_Implementation(UGripMotionControllerComponent* GrippingController, const FBPActorGripInformation& GripInformation) override;

	// Event triggered on the interfaced object when grip is released
	void OnGripRelease_Implementation(UGripMotionControllerComponent* ReleasingController, const FBPActorGripInformation& GripInformation, bool bWasSocketed = false) override;

protected:

	FVRTwoHandDialHand* FindHand(UGripMotionControllerComponent* Controller, uint8 GripID);

	// Moves the dial by the combined movement of every holding hand, runs once per frame
	void UpdateDialFromHands();

	// True if the dial is sitting on one of its limits (same checks as the single hand dial)
	bool IsDialAtLimit() const;

	// True if the dial is on a limit and a hand at LimitTest would push it past
	bool IsHandPastLimit(float LimitTest) const;

	uint64 LastHandUpdateFrame;
};
