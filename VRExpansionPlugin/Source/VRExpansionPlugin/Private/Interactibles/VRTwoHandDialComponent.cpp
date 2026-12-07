// Fill out your copyright notice in the Description page of Project Settings.

#include "Interactibles/VRTwoHandDialComponent.h"
#include UE_INLINE_GENERATED_CPP_BY_NAME(VRTwoHandDialComponent)

#include "GripMotionControllerComponent.h"
#include "Grippables/HandSocketComponent.h"

//=============================================================================
UVRTwoHandDialComponent::UVRTwoHandDialComponent(const FObjectInitializer& ObjectInitializer)
	: Super(ObjectInitializer)
{
	MaxHoldingHands = 2;
	HandBlendMode = EVRTwoHandDialBlendMode::Average;
	bOnlyAllowSameOwnerHands = true;
	bKeepHandsOnSeparateSlots = true;
	LastHandUpdateFrame = MAX_uint64;
}

FVRTwoHandDialHand* UVRTwoHandDialComponent::FindHand(UGripMotionControllerComponent* Controller, uint8 GripID)
{
	return HoldingHands.FindByKey(FBPGripPair(Controller, GripID));
}

bool UVRTwoHandDialComponent::IsDialAtLimit() const
{
	float MaxCheckValue = bUseRollover ? -CClockwiseMaximumDialAngle : 360.0f - CClockwiseMaximumDialAngle;

	if (FMath::IsNearlyZero(CClockwiseMaximumDialAngle))
	{
		return CurRotBackEnd == ClockwiseMaximumDialAngle || CurRotBackEnd == 0.f;
	}
	else if (FMath::IsNearlyZero(ClockwiseMaximumDialAngle))
	{
		return CurRotBackEnd == MaxCheckValue || CurRotBackEnd == 0.f;
	}

	return CurRotBackEnd == ClockwiseMaximumDialAngle || CurRotBackEnd == MaxCheckValue;
}

bool UVRTwoHandDialComponent::IsHandPastLimit(float LimitTest) const
{
	if (!IsDialAtLimit())
		return false;

	float MaxCheckValue = bUseRollover ? -CClockwiseMaximumDialAngle : 360.0f - CClockwiseMaximumDialAngle;

	if (FMath::IsNearlyZero(CClockwiseMaximumDialAngle))
	{
		return LimitTest > ClockwiseMaximumDialAngle;
	}
	else if (FMath::IsNearlyZero(ClockwiseMaximumDialAngle))
	{
		return LimitTest < MaxCheckValue;
	}

	return LimitTest > ClockwiseMaximumDialAngle && LimitTest < MaxCheckValue;
}

void UVRTwoHandDialComponent::UpdateDialFromHands()
{
	FTransform CurrentRelativeTransform = InitialRelativeTransform * UVRInteractibleFunctionLibrary::Interactible_GetCurrentParentTransform(this);

	float DeltaSum = 0.f;
	float LargestDelta = 0.f;
	int32 NumHands = 0;

	for (FVRTwoHandDialHand& Hand : HoldingHands)
	{
		UGripMotionControllerComponent* HandController = Hand.HoldingGrip.HoldingController;
		if (!Hand.bInitialized || !IsValid(HandController))
			continue;

		float HandDelta = 0.f;

		if (!bDialUseDirectHandRotation)
		{
			FVector CurInteractorLocation = CurrentRelativeTransform.InverseTransformPosition(HandController->GetPivotLocation());
			float NewRot = FRotator::ClampAxis(UVRInteractibleFunctionLibrary::GetAtan2Angle(DialRotationAxis, CurInteractorLocation));

			HandDelta = RotationScaler * FMath::FindDeltaAngleDegrees(Hand.LastGripRot, NewRot);

			// While the dial sits on a limit, a hand that has gone around past it adds nothing until it comes back
			float LimitTest = FRotator::ClampAxis((NewRot - Hand.LimitBaseGripRot) + Hand.LimitBaseRotBackEnd);
			if (IsHandPastLimit(LimitTest))
			{
				HandDelta = 0.f;
			}

			Hand.LastGripRot = NewRot;
		}
		else
		{
			FRotator CurRotation = HandController->GetComponentRotation();
			HandDelta = RotationScaler * UVRInteractibleFunctionLibrary::GetAxisValue(InteractorRotationAxis, (CurRotation - Hand.LastRotation).GetNormalized());
			Hand.LastRotation = CurRotation;
		}

		DeltaSum += HandDelta;
		if (FMath::Abs(HandDelta) > FMath::Abs(LargestDelta))
		{
			LargestDelta = HandDelta;
		}

		NumHands++;
	}

	if (NumHands < 1)
		return;

	float DeltaRot = 0.f;
	if (HandBlendMode == EVRTwoHandDialBlendMode::LargestMovement)
	{
		DeltaRot = LargestDelta;
	}
	else
	{
		DeltaRot = DeltaSum / NumHands;
	}

	AddDialAngle(DeltaRot, true);

	// Off a limit, move every hands limit base up to where the dial is now.
	// On a limit the bases stay put, so the limit check sees how far past it each hand has gone.
	if (!bDialUseDirectHandRotation && !IsDialAtLimit())
	{
		for (FVRTwoHandDialHand& Hand : HoldingHands)
		{
			Hand.LimitBaseGripRot = Hand.LastGripRot;
			Hand.LimitBaseRotBackEnd = CurRotBackEnd;
		}
	}
}

void UVRTwoHandDialComponent::TickGrip_Implementation(UGripMotionControllerComponent* GrippingController, const FBPActorGripInformation& GripInformation, float DeltaTime)
{
	// Every holding hand gets a TickGrip, the dial is moved once per frame from all of them
	if (LastHandUpdateFrame != GFrameCounter)
	{
		LastHandUpdateFrame = GFrameCounter;
		UpdateDialFromHands();
	}

	FVRTwoHandDialHand* Hand = FindHand(GrippingController, GripInformation.GripID);
	if (!Hand || !Hand->bInitialized)
		return;

	// Handle the auto drop for this hand
	if (BreakDistance > 0.f && GrippingController->HasGripAuthority(GripInformation) && FVector::DistSquared(Hand->InitialDropLocation, this->GetComponentTransform().InverseTransformPosition(GrippingController->GetPivotLocation())) >= FMath::Square(BreakDistance))
	{
		if (GrippingController->OnGripOutOfRange.IsBound())
		{
			GrippingController->OnGripOutOfRange.Broadcast(GripInformation, GripInformation.GripDistance);
		}
		else
		{
			GrippingController->DropObjectByInterface(this, GripInformation.GripID);
		}
	}
}

void UVRTwoHandDialComponent::OnGrip_Implementation(UGripMotionControllerComponent* GrippingController, const FBPActorGripInformation& GripInformation)
{
	FVRTwoHandDialHand* Hand = FindHand(GrippingController, GripInformation.GripID);
	if (!Hand)
	{
		// SetHeld normally adds the hand first
		Hand = &HoldingHands.AddDefaulted_GetRef();
		Hand->HoldingGrip = FBPGripPair(GrippingController, GripInformation.GripID);
	}

	FTransform CurrentRelativeTransform = InitialRelativeTransform * UVRInteractibleFunctionLibrary::Interactible_GetCurrentParentTransform(this);

	// This lets me use the correct original location over the network without changes
	FTransform ReversedRelativeTransform = FTransform(GripInformation.RelativeTransform.ToInverseMatrixWithScale());
	FTransform CurrentTransform = this->GetComponentTransform();
	FTransform RelativeToGripTransform = ReversedRelativeTransform * CurrentTransform;

	Hand->InitialDropLocation = ReversedRelativeTransform.GetTranslation();
	Hand->SlotName = GripInformation.SlotName;

	if (!bDialUseDirectHandRotation)
	{
		FVector GripInteractorLocation = CurrentRelativeTransform.InverseTransformPosition(RelativeToGripTransform.GetTranslation());
		Hand->LastGripRot = FRotator::ClampAxis(UVRInteractibleFunctionLibrary::GetAtan2Angle(DialRotationAxis, GripInteractorLocation));
		Hand->LimitBaseGripRot = Hand->LastGripRot;
		Hand->LimitBaseRotBackEnd = CurRotBackEnd;
	}
	else
	{
		Hand->LastRotation = RelativeToGripTransform.GetRotation().Rotator(); // Forcing into world space now so that initial can be correct over the network
	}

	Hand->bInitialized = true;
	bIsLerping = false;
}

void UVRTwoHandDialComponent::OnGripRelease_Implementation(UGripMotionControllerComponent* ReleasingController, const FBPActorGripInformation& GripInformation, bool bWasSocketed)
{
	// SetHeld already removed the hand, this is in case it was not called
	int32 HandIndex = HoldingHands.IndexOfByKey(FBPGripPair(ReleasingController, GripInformation.GripID));
	if (HandIndex != INDEX_NONE)
	{
		HoldingHands.RemoveAt(HandIndex);
	}

	// Snapping and lerping back only happen once the last hand lets go
	if (HoldingHands.Num() < 1)
	{
		Super::OnGripRelease_Implementation(ReleasingController, GripInformation, bWasSocketed);
	}
}

bool UVRTwoHandDialComponent::DenyGripping_Implementation(UGripMotionControllerComponent* GripInitiator)
{
	if (Super::DenyGripping_Implementation(GripInitiator))
		return true;

	if (HoldingHands.Num() >= MaxHoldingHands)
		return true;

	if (GripInitiator)
	{
		for (FVRTwoHandDialHand& Hand : HoldingHands)
		{
			UGripMotionControllerComponent* HeldController = Hand.HoldingGrip.HoldingController;
			if (!IsValid(HeldController))
				continue;

			// This hand is already holding it
			if (HeldController == GripInitiator)
				return true;

			if (bOnlyAllowSameOwnerHands && HeldController->GetOwner() != GripInitiator->GetOwner())
				return true;
		}
	}

	return false;
}

bool UVRTwoHandDialComponent::AllowsMultipleGrips_Implementation()
{
	return MaxHoldingHands > 1;
}

void UVRTwoHandDialComponent::ClosestGripSlotInRange_Implementation(FVector WorldLocation, bool bSecondarySlot, bool& bHadSlotInRange, FTransform& SlotWorldTransform, FName& SlotName, UGripMotionControllerComponent* CallingController, FName OverridePrefix)
{
	// The slots that the other hands are holding
	TArray<FName, TInlineAllocator<4>> TakenSlots;

	if (bKeepHandsOnSeparateSlots)
	{
		for (FVRTwoHandDialHand& Hand : HoldingHands)
		{
			if (Hand.HoldingGrip.HoldingController != CallingController && !Hand.SlotName.IsNone())
			{
				TakenSlots.Add(Hand.SlotName);
			}
		}
	}

	if (TakenSlots.Num() < 1)
	{
		Super::ClosestGripSlotInRange_Implementation(WorldLocation, bSecondarySlot, bHadSlotInRange, SlotWorldTransform, SlotName, CallingController, OverridePrefix);
		return;
	}

	// Same search as UVRExpansionFunctionLibrary::GetGripSlotInRangeByTypeName_Component, skipping the taken slots
	bHadSlotInRange = false;
	SlotWorldTransform = FTransform::Identity;
	SlotName = NAME_None;

	if (OverridePrefix.IsNone())
		bSecondarySlot ? OverridePrefix = "VRGripS" : OverridePrefix = "VRGripP";

	FString GripIdentifier = OverridePrefix.ToString();
	FTransform CurrentTransform = this->GetComponentTransform();
	FVector RelativeWorldLocation = CurrentTransform.InverseTransformPosition(WorldLocation);
	float MaxRange = FMath::Square(bSecondarySlot ? SecondarySlotRange : PrimarySlotRange);

	float ClosestSlotDistance = -0.1f;
	FName ClosestMeshSocket = NAME_None;
	UHandSocketComponent* TargetHandSocket = nullptr;

	// Mesh sockets
	TArray<FName> SocketNames = this->GetAllSocketNames();
	for (FName& MeshSocketName : SocketNames)
	{
		if (TakenSlots.Contains(MeshSocketName) || !MeshSocketName.ToString().Contains(GripIdentifier, ESearchCase::IgnoreCase, ESearchDir::FromStart))
			continue;

		float vecLen = FVector::DistSquared(RelativeWorldLocation, this->GetSocketTransform(MeshSocketName, ERelativeTransformSpace::RTS_Component).GetLocation());

		if (MaxRange >= vecLen && (ClosestSlotDistance < 0.0f || vecLen < ClosestSlotDistance))
		{
			ClosestSlotDistance = vecLen;
			ClosestMeshSocket = MeshSocketName;
			bHadSlotInRange = true;
		}
	}

	// Hand socket components
	TArray<UHandSocketComponent*> RotationallyMatchingHandSockets;
	for (USceneComponent* AttachChild : this->GetAttachChildren())
	{
		UHandSocketComponent* SocketComp = Cast<UHandSocketComponent>(AttachChild);
		if (!SocketComp || SocketComp->bDisabled || TakenSlots.Contains(SocketComp->GetFName()))
			continue;

		FName BoneName = SocketComp->GetAttachSocketName();
		FString SlotPrefix = BoneName != NAME_None ? BoneName.ToString() + SocketComp->SlotPrefix.ToString() : SocketComp->SlotPrefix.ToString();

		if (!SlotPrefix.Contains(GripIdentifier, ESearchCase::IgnoreCase, ESearchDir::FromStart))
			continue;

		FVector SocketRelativeLocation = CurrentTransform.InverseTransformPosition(SocketComp->GetHandSocketTransform(CallingController, true).GetLocation());
		float vecLen = FVector::DistSquared(RelativeWorldLocation, SocketRelativeLocation);

		if (!SocketComp->bAlwaysInRange)
		{
			float RangeVal = (SocketComp->OverrideDistance > 0.0f ? FMath::Square(SocketComp->OverrideDistance) : MaxRange);
			if (RangeVal < vecLen || (ClosestSlotDistance >= 0.0f && vecLen >= ClosestSlotDistance))
				continue;
		}

		if (SocketComp->bMatchRotation)
		{
			RotationallyMatchingHandSockets.Add(SocketComp);
		}
		else
		{
			TargetHandSocket = SocketComp;
			ClosestSlotDistance = vecLen;
			bHadSlotInRange = true;
		}
	}

	// Sort through any hand sockets flagged as rotationally matched, closest rotation wins
	if (RotationallyMatchingHandSockets.Num() > 0 && CallingController)
	{
		FQuat ControllerRot = CallingController->GetPivotTransform().GetRotation();
		float ClosestAngle = -1.0f;

		for (UHandSocketComponent* SocketComp : RotationallyMatchingHandSockets)
		{
			float CheckAngle = ControllerRot.AngularDistance(SocketComp->GetHandSocketTransform(CallingController, true).GetRotation());
			if (ClosestAngle < 0.0f || CheckAngle < ClosestAngle)
			{
				TargetHandSocket = SocketComp;
				ClosestAngle = CheckAngle;
			}
		}

		bHadSlotInRange = true;
	}

	if (bHadSlotInRange)
	{
		if (TargetHandSocket)
		{
			SlotWorldTransform = TargetHandSocket->GetHandSocketTransform(CallingController);
			SlotName = TargetHandSocket->GetFName();
		}
		else
		{
			SlotWorldTransform = this->GetSocketTransform(ClosestMeshSocket);
			SlotName = ClosestMeshSocket;
		}

		SlotWorldTransform.SetScale3D(FVector(1.0f));
	}
}

void UVRTwoHandDialComponent::IsHeld_Implementation(TArray<FBPGripPair>& CurHoldingControllers, bool& bCurIsHeld)
{
	CurHoldingControllers.Empty(HoldingHands.Num());
	for (FVRTwoHandDialHand& Hand : HoldingHands)
	{
		CurHoldingControllers.Add(Hand.HoldingGrip);
	}

	bCurIsHeld = bIsHeld;
}

void UVRTwoHandDialComponent::SetHeld_Implementation(UGripMotionControllerComponent* NewHoldingController, uint8 GripID, bool bNewIsHeld)
{
	if (bNewIsHeld)
	{
		if (!FindHand(NewHoldingController, GripID))
		{
			FVRTwoHandDialHand& NewHand = HoldingHands.AddDefaulted_GetRef();
			NewHand.HoldingGrip = FBPGripPair(NewHoldingController, GripID);
		}

		if (MovementReplicationSetting != EGripMovementReplicationSettings::ForceServerSideMovement)
		{
			if (!bIsHeld)
				bOriginalReplicatesMovement = bReplicateMovement;
			bReplicateMovement = false;
		}
	}
	else
	{
		int32 HandIndex = HoldingHands.IndexOfByKey(FBPGripPair(NewHoldingController, GripID));
		if (HandIndex != INDEX_NONE)
		{
			HoldingHands.RemoveAt(HandIndex);
		}

		if (HoldingHands.Num() < 1 && MovementReplicationSetting != EGripMovementReplicationSettings::ForceServerSideMovement)
		{
			bReplicateMovement = bOriginalReplicatesMovement;
		}
	}

	bIsHeld = HoldingHands.Num() > 0;

	// Keep the single hand value pointing at the first hand for anything reading it
	if (bIsHeld)
	{
		HoldingGrip = HoldingHands[0].HoldingGrip;
	}
	else
	{
		HoldingGrip.Clear();
	}
}
