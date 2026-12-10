// Copyright 1998-2016 Epic Games, Inc. All Rights Reserved.

#include "Misc/VRRenderTargetManager.h"
#include UE_INLINE_GENERATED_CPP_BY_NAME(VRRenderTargetManager)

#include "Engine/World.h"
#include "GlobalRenderResources.h"
#include "Components/ActorComponent.h"
#include "Kismet/GameplayStatics.h"
#include "GameFramework/Pawn.h"
#include "GameFramework/PlayerState.h"
#include "GameFramework/PlayerController.h"
#include "Engine/TextureRenderTarget2D.h"
#include "Engine/Texture2D.h"
#include "TextureResource.h"
#include "PixelFormat.h"
#include "CanvasTypes.h"
#include "Kismet/KismetMathLibrary.h"
#include "Kismet/KismetRenderingLibrary.h"
#include "Engine/CanvasRenderTarget2D.h"
#include "Engine/Canvas.h"
#include "GeomTools.h"
#include "Serialization/ArchiveSaveCompressedProxy.h"
#include "Serialization/ArchiveLoadCompressedProxy.h"
#include "Materials/Material.h"
#include "Net/UnrealNetwork.h"
#include "RHIGPUReadback.h"
#include "RenderingThread.h"
#include "Math/Float16.h"
#include <atomic>

// Iris
#include "Serializers/SerializerHelpers.h"
#include "Iris/Serialization/ObjectNetSerializer.h"
#include "Iris/Core/NetObjectReference.h"
#include "Iris/Serialization/NetSerializerDelegates.h"
#include "Iris/Serialization/NetSerializers.h"
#include "Iris/ReplicationState/PropertyNetSerializerInfoRegistry.h"
#include "Iris/ReplicationState/ReplicationStateDescriptorBuilder.h"
#include "Templates/IsPODType.h"

#include "Iris/Serialization/SoftObjectNetSerializers.h"
#include "Iris/Serialization/NetSerializerArrayStorage.h"

namespace RLE_Funcs
{
	enum RLE_Flags
	{
		RLE_CompressedByte = 1,
		RLE_CompressedShort = 2,
		RLE_Compressed24 = 3,
		RLE_NotCompressedByte = 4,
		RLE_NotCompressedShort = 5,
		RLE_NotCompressed24 = 6,
		//RLE_Empty = 3,
		//RLE_AllSame = 4,
		RLE_ContinueRunByte = 7,
		RLE_ContinueRunShort = 8,
		RLE_ContinueRun24 = 9
	};

	template <typename DataType>
	static bool RLEEncodeLine(TArray<DataType>* LineToEncode, TArray<uint8>* EncodedLine);

	template <typename DataType>
	static bool RLEEncodeBuffer(DataType* BufferToEncode, uint32 EncodeLength, TArray<uint8>* EncodedLine);

	template <typename DataType>
	static void RLEDecodeLine(TArray<uint8>* LineToDecode, TArray<DataType>* DecodedLine, bool bCompressed, uint32 MaxDecodedNum = MAX_uint32);

	template <typename DataType>
	static void RLEDecodeLine(const uint8* LineToDecode, uint32 Num, TArray<DataType>* DecodedLine, bool bCompressed, uint32 MaxDecodedNum = MAX_uint32);

	static inline void RLEWriteContinueFlag(uint32 Count, uint8** loc);

	template <typename DataType>
	static inline void RLEWriteRunFlag(uint32 Count, uint8** loc, TArray<DataType>& Data, bool bCompressed);
}

// Largest replicated texture dimension accepted when decoding a received render target
static constexpr int32 VRRenderTargetMaxReplicatedDimension = 16384;

// Pending CPU copy of the render target (for catching up newly relevant clients), shared with the render thread
struct FVRRenderTargetReadbackRequest
{
	enum class EState : uint8 { Pending, Complete, Failed };

	TUniquePtr<FRHIGPUTextureReadback> Readback;
	FIntPoint Size = FIntPoint::ZeroValue;
	EPixelFormat PixelFormat = PF_Unknown;
	TArray<uint16> Pixels565; // Written on the render thread, read on the game thread once Complete
	std::atomic<EState> State{ EState::Pending };
	std::atomic<bool> bPollInFlight{ false };
};

namespace VRRenderTargetReadback
{
	static uint16 To565(const FColor& Col)
	{
		return static_cast<uint16>((Col.R >> 3) << 11 | (Col.G >> 2) << 5 | (Col.B >> 3));
	}

	// Same result as ReadSurfaceData with RCM_UNorm (RHISurfaceDataConversion.h) followed by the 565 packing.
	// The manager creates its render target as half float RGBA, BGRA8 covers an RHI substituting the format.
	static bool ConvertTo565(EPixelFormat Format, int32 Width, int32 Height, const uint8* In, uint32 SrcPitch, TArray<uint16>& Out)
	{
		if (!In || Width <= 0 || Height <= 0 || (Format != PF_FloatRGBA && Format != PF_B8G8R8A8))
		{
			return false;
		}

		Out.SetNumUninitialized(Width * Height);
		uint16* Dest = Out.GetData();

		if (Format == PF_B8G8R8A8)
		{
			for (int32 Y = 0; Y < Height; Y++)
			{
				const FColor* Src = reinterpret_cast<const FColor*>(In + Y * SrcPitch);
				for (int32 X = 0; X < Width; X++)
				{
					*Dest++ = To565(Src[X]);
				}
			}
			return true;
		}

		// Half float RGBA: range compressed to the image min / max, then converted to gamma space
		float MinC[3] = { 0.0f, 0.0f, 0.0f };
		float MaxC[3] = { 1.0f, 1.0f, 1.0f };

		for (int32 Y = 0; Y < Height; Y++)
		{
			const FFloat16* Src = reinterpret_cast<const FFloat16*>(In + Y * SrcPitch);
			for (int32 X = 0; X < Width * 4; X += 4)
			{
				for (int32 C = 0; C < 3; C++)
				{
					const float V = Src[X + C];
					MinC[C] = FMath::Min(MinC[C], V);
					MaxC[C] = FMath::Max(MaxC[C], V);
				}
			}
		}

		for (int32 Y = 0; Y < Height; Y++)
		{
			const FFloat16* Src = reinterpret_cast<const FFloat16*>(In + Y * SrcPitch);
			for (int32 X = 0; X < Width * 4; X += 4)
			{
				const FLinearColor Linear(
					((float)Src[X] - MinC[0]) / (MaxC[0] - MinC[0]),
					((float)Src[X + 1] - MinC[1]) / (MaxC[1] - MinC[1]),
					((float)Src[X + 2] - MinC[2]) / (MaxC[2] - MinC[2]),
					1.0f);
				*Dest++ = To565(Linear.ToFColor(true));
			}
		}
		return true;
	}
}

UVRRenderTargetManager::UVRRenderTargetManager(const FObjectInitializer& ObjectInitializer)
	: Super(ObjectInitializer)
{

	PrimaryComponentTick.bCanEverTick = true;
	PrimaryComponentTick.bStartWithTickEnabled = true;

	PollRelevancyTime = 0.1f;
	DrawRate = 0.0333f;

	bIsStoringImage = false;
	RenderTarget = nullptr;
	RenderTargetWidth = 100;
	RenderTargetHeight = 100;
	ClearColor = FColor::White;

	TextureBlobSize = 512;
	MaxBytesPerSecondRate = 5000;

	bInitiallyReplicateTexture = false;
	bIsLoadingTextureBuffer = false;
	bRenderTargetChangedSinceStore = true;

	OwnerIDCounter = 0;
}

bool UVRRenderTargetManager::SendDrawOperations_Validate(const TArray<FRenderManagerOperation>& RenderOperationStoreList)
{
	return true;
}

void UVRRenderTargetManager::SendDrawOperations_Implementation(const TArray<FRenderManagerOperation>& RenderOperationStoreList)
{
	if (GetNetMode() == ENetMode::NM_Client)
	{
		RenderOperationStore.Append(RenderOperationStoreList);
	}

	DrawOperations();
}


void UVRRenderTargetManager::AddLineDrawOperation(FVector2D Point1, FVector2D Point2, FColor Color, int32 Thickness)
{
	FRenderManagerOperation NewOperation;
	NewOperation.OperationType = ERenderManagerOperationType::Op_LineDraw;
	NewOperation.Color = Color;
	NewOperation.P1 = Point1;
	NewOperation.P2 = Point2;
	NewOperation.Thickness = (uint32)Thickness;

	if (GetNetMode() < ENetMode::NM_Client)
		RenderOperationStore.Add(NewOperation);
	else
		LocalRenderOperationStore.Add(NewOperation);

	if (!DrawHandle.IsValid())
		GetWorld()->GetTimerManager().SetTimer(DrawHandle, this, &UVRRenderTargetManager::DrawPoll, DrawRate, true);

	// Send to server now
}

void UVRRenderTargetManager::AddTextureDrawOperation(FVector2D Position, UTexture2D* TextureToDisplay)
{

	if (!TextureToDisplay)
		return;

	FRenderManagerOperation NewOperation;
	NewOperation.OperationType = ERenderManagerOperationType::Op_TexDraw;
	NewOperation.P1 = Position;
	NewOperation.Texture = TextureToDisplay;

	if (GetNetMode() < ENetMode::NM_Client)
		RenderOperationStore.Add(NewOperation);
	else
		LocalRenderOperationStore.Add(NewOperation);

	if (!DrawHandle.IsValid())
		GetWorld()->GetTimerManager().SetTimer(DrawHandle, this, &UVRRenderTargetManager::DrawPoll, DrawRate, true);

	// Send to server now
}

void UVRRenderTargetManager::AddMaterialTrianglesDrawOperation(TArray<FCanvasUVTri> Tris, UMaterial* Material)
{

	if (!Tris.Num())
		return;

	FRenderManagerOperation NewOperation;
	NewOperation.OperationType = ERenderManagerOperationType::Op_TriDraw;
	NewOperation.Color = Tris[0].V0_Color.ToFColor(true);

	NewOperation.Tris.AddUninitialized(Tris.Num());
	int Counter = 0;
	FRenderManagerTri RenderTri;
	for (FCanvasUVTri Tri : Tris)
	{
		RenderTri.P1 = Tri.V0_Pos;
		RenderTri.P2 = Tri.V1_Pos;
		RenderTri.P3 = Tri.V2_Pos;
		NewOperation.Tris[Counter++] = RenderTri;
	}

	NewOperation.Material = Material;

	if (GetNetMode() < ENetMode::NM_Client)
		RenderOperationStore.Add(NewOperation);
	else
		LocalRenderOperationStore.Add(NewOperation);

	if (!DrawHandle.IsValid())
		GetWorld()->GetTimerManager().SetTimer(DrawHandle, this, &UVRRenderTargetManager::DrawPoll, DrawRate, true);

	// Send to server now
}

void UVRRenderTargetManager::DrawOperation(UCanvas* Canvas, const FRenderManagerOperation& Operation)
{
	if (IsValid(LocalProxy) && LocalProxy->OwnersID == Operation.OwnerID)
	{
		return;
	}

	switch (Operation.OperationType)
	{
	case ERenderManagerOperationType::Op_LineDraw:
	{
		FCanvasLineItem LineItem;
		LineItem.Origin = FVector(Operation.P1.X, Operation.P1.Y, 0.f);
		LineItem.EndPos = FVector(Operation.P2.X, Operation.P2.Y, 0.f);
		LineItem.LineThickness = (float)Operation.Thickness;
		LineItem.SetColor(Operation.Color.ReinterpretAsLinear());
		Canvas->DrawItem(LineItem);
	}break;
	case ERenderManagerOperationType::Op_TexDraw:
	{
		// Soft reference, load it if this machine doesn't have it yet
		UTexture2D* OpTexture = Operation.Texture.Get();
		if (!OpTexture && !Operation.Texture.IsNull())
		{
			OpTexture = Operation.Texture.LoadSynchronous();
		}

		if (OpTexture && OpTexture->GetResource())
		{
			//FTexture* RenderTextureResource = (RenderBase) ? RenderBase->Resource : GWhiteTexture;
			FCanvasTileItem TileItem(Operation.P1, OpTexture->GetResource(), FVector2D(OpTexture->GetSizeX(), OpTexture->GetSizeY()), FVector2D(0, 0), FVector2D(1.f, 1.f), FLinearColor::White);
			TileItem.BlendMode = FCanvas::BlendToSimpleElementBlend(EBlendMode::BLEND_Translucent);
			Canvas->DrawItem(TileItem);
		}
	}break;
	case ERenderManagerOperationType::Op_TriDraw:
	{
		if (Operation.Tris.Num() && Operation.Material)
		{
			FCanvasTriangleItem TriangleItem(FVector2D::ZeroVector, FVector2D::ZeroVector, FVector2D::ZeroVector, NULL);
			TriangleItem.MaterialRenderProxy = Operation.Material->GetRenderProxy();

			FCanvasUVTri triStore;
			triStore.V0_Color = Operation.Color;
			triStore.V1_Color = Operation.Color;
			triStore.V2_Color = Operation.Color;

			TriangleItem.TriangleList.Reset(Operation.Tris.Num());
			TriangleItem.TriangleList.AddUninitialized(Operation.Tris.Num());
			uint32 Counter = 0;
			for (FRenderManagerTri Tri : Operation.Tris)
			{
				triStore.V0_Pos = Tri.P1;
				triStore.V1_Pos = Tri.P2;
				triStore.V2_Pos = Tri.P3;
				TriangleItem.TriangleList[Counter++] = triStore;
			}

			Canvas->DrawItem(TriangleItem);
		}
	}break;
	}

}

void UVRRenderTargetManager::DrawPoll()
{
	if (!RenderOperationStore.Num() && !LocalRenderOperationStore.Num())
	{
		GetWorld()->GetTimerManager().ClearTimer(DrawHandle);
		return;
	}

	if (GetNetMode() < ENetMode::NM_Client)
	{
		SendDrawOperations(RenderOperationStore);
	}
	else
	{
		if (LocalRenderOperationStore.Num())
		{
			// Send operations to server
			if (IsValid(LocalProxy))
			{
				LocalProxy->SendLocalDrawOperations(LocalRenderOperationStore);
			}

			RenderOperationStore.Append(LocalRenderOperationStore);
			LocalRenderOperationStore.Empty();
		}

		DrawOperations();
	}
}

void UVRRenderTargetManager::DrawOperations()
{

	if (bIsLoadingTextureBuffer)
	{
		if (!DrawHandle.IsValid())
			GetWorld()->GetTimerManager().SetTimer(DrawHandle, this, &UVRRenderTargetManager::DrawPoll, DrawRate, true);

		return;
	}

	if (GetNetMode() == ENetMode::NM_DedicatedServer)
	{
		RenderOperationStore.Empty();
		return;
	}

	UWorld* World = GetWorld();

	if (!World || !World->GetBegunPlay())
		return;

	if (!IsValid(RenderTarget))
	{
		RenderOperationStore.Empty();
		return;
	}

	// Reference to the Render Target resource
	FTextureRenderTargetResource* RenderTargetResource = RenderTarget->GameThread_GetRenderTargetResource();

	// Retrieve a UCanvas form the world to avoid creating a new one each time
	UCanvas* CanvasToUse = World->GetCanvasForDrawMaterialToRenderTarget();

	if (!RenderTargetResource || !CanvasToUse)
	{
		RenderOperationStore.Empty();
		return;
	}

	// Creates a new FCanvas for rendering
	FCanvas RenderCanvas(
		RenderTargetResource,
		nullptr,
		World,
		World->GetFeatureLevel());

	// Setup the canvas with the FCanvas reference
	CanvasToUse->Init(RenderTarget->SizeX, RenderTarget->SizeY, nullptr, &RenderCanvas);
	CanvasToUse->Update();

	{
		if (RenderOperationStore.Num() > 0)
		{
			// The stored snapshot for newly relevant clients is out of date now
			bRenderTargetChangedSinceStore = true;
		}

		for (const FRenderManagerOperation& opt : RenderOperationStore)
		{
			DrawOperation(CanvasToUse, opt);
		}

		RenderOperationStore.Empty();

		// Perform the drawing
		RenderCanvas.Flush_GameThread();

		// Cleanup the FCanvas reference, to delete it
		CanvasToUse->Canvas = NULL;
	}
}


ARenderTargetReplicationProxy::ARenderTargetReplicationProxy(const FObjectInitializer& ObjectInitializer)
	: Super(ObjectInitializer)
{
	bOnlyRelevantToOwner = true;
	bNetUseOwnerRelevancy = true;
	bReplicates = true;
	PrimaryActorTick.bCanEverTick = false;
	SetReplicateMovement(false);
	bWaitingForManager = false;
}

void ARenderTargetReplicationProxy::OnRep_Manager()
{
	// If our manager is valid, save off a reference to ourselves to the local copy.
	if (IsValid(OwningManager))
	{
		OwningManager->LocalProxy = this;

		// If we loaded a texture before the manager loaded
		if (bWaitingForManager)
		{
			OwningManager->bIsLoadingTextureBuffer = false;
			OwningManager->RenderTargetStore = TextureStore;
			TextureStore.Reset();
			TextureStore.PackedData.Empty();
			TextureStore.UnpackedData.Empty();
			//GEngine->AddOnScreenDebugMessage(-1, 5.f, FColor::Orange, FString::Printf(TEXT("Recieved Texture, total byte count: %i"), OwningManager->RenderTargetStore.PackedData.Num()));
			OwningManager->DeCompressRenderTarget2D();
			bWaitingForManager = false;
		}
	}
}

bool ARenderTargetReplicationProxy::SendLocalDrawOperations_Validate(const TArray<FRenderManagerOperation>& LocalRenderOperationStoreList)
{
	return true;
}

void ARenderTargetReplicationProxy::SendLocalDrawOperations_Implementation(const TArray<FRenderManagerOperation>& LocalRenderOperationStoreList)
{
	if (IsValid(OwningManager))
	{
		OwningManager->RenderOperationStore.Append(LocalRenderOperationStoreList);

		// ID the render operations to the player that sent them in
		if (APlayerController* OwningPlayer = Cast<APlayerController>(GetOwner()))
		{
			for (int i = (OwningManager->RenderOperationStore.Num() - LocalRenderOperationStoreList.Num()); i < OwningManager->RenderOperationStore.Num(); i++)
			{
				OwningManager->RenderOperationStore[i].OwnerID = OwnersID;
			}
		}

		if (!OwningManager->DrawHandle.IsValid())
			GetWorld()->GetTimerManager().SetTimer(OwningManager->DrawHandle, OwningManager.Get(), &UVRRenderTargetManager::DrawPoll, OwningManager->DrawRate, true);
	}
}

void ARenderTargetReplicationProxy::InitTextureSend_Implementation(int32 Width, int32 Height, int32 TotalDataCount, int32 BlobCount, EPixelFormat PixelFormat, bool bIsZipped)
{
	TextureStore.Reset();
	TextureStore.PixelFormat = PixelFormat;
	TextureStore.bIsZipped = bIsZipped;
	TextureStore.Width = Width;
	TextureStore.Height = Height;

	TextureStore.PackedData.Reset(TotalDataCount);
	TextureStore.PackedData.AddUninitialized(TotalDataCount);

	BlobNum = BlobCount;

	if (IsValid(OwningManager))
	{
		OwningManager->bIsLoadingTextureBuffer = true;
	}

	Ack_InitTextureSend(TotalDataCount);
}

bool ARenderTargetReplicationProxy::Ack_InitTextureSend_Validate(int32 TotalDataCount)
{
	return true;
}

void ARenderTargetReplicationProxy::Ack_InitTextureSend_Implementation(int32 TotalDataCount)
{
	if (TotalDataCount == TextureStore.PackedData.Num())
	{
		BlobNum = 0;

		// Calculate time offset to achieve our max bytes per second with the given blob size
		float SendRate = 1.f / (MaxBytesPerSecondRate / (float)TextureBlobSize);

		GetWorld()->GetTimerManager().SetTimer(SendTimer_Handle, this, &ARenderTargetReplicationProxy::SendNextDataBlob, SendRate, true);

		// Start sending data blobs
		//SendNextDataBlob();
	}
}

void ARenderTargetReplicationProxy::SendInitMessage()
{
	int32 TotalBlobs = TextureStore.PackedData.Num() / TextureBlobSize + (TextureStore.PackedData.Num() % TextureBlobSize > 0 ? 1 : 0);

	InitTextureSend(TextureStore.Width, TextureStore.Height, TextureStore.PackedData.Num(), TotalBlobs, TextureStore.PixelFormat, TextureStore.bIsZipped);

}

void ARenderTargetReplicationProxy::SendNextDataBlob()
{
	if (!IsValidChecked(this) || !this->GetOwner() || !IsValid(this->GetOwner()))
	{	
		TextureStore.Reset();
		TextureStore.PackedData.Empty();
		TextureStore.UnpackedData.Empty();
		BlobNum = 0;
		if (SendTimer_Handle.IsValid())
			GetWorld()->GetTimerManager().ClearTimer(SendTimer_Handle);

		return;
	}

	BlobNum++;
	int32 TotalBlobs = TextureStore.PackedData.Num() / TextureBlobSize + (TextureStore.PackedData.Num() % TextureBlobSize > 0 ? 1 : 0);

	if (BlobNum <= TotalBlobs)
	{
		TArray<uint8> BlobStore;
		// The last blob holds the remainder, which is a full blob when the data size is an exact multiple of the blob size
		int32 BlobLen = FMath::Min(TextureBlobSize, TextureStore.PackedData.Num() - ((BlobNum - 1) * TextureBlobSize));


		BlobStore.AddUninitialized(BlobLen);
		uint8* MemLoc = TextureStore.PackedData.GetData();
		int32 MemCount = (BlobNum - 1) * TextureBlobSize;
		MemLoc += MemCount;

		FMemory::Memcpy(BlobStore.GetData(), MemLoc, BlobLen);

		ReceiveTextureBlob(BlobStore, MemCount, BlobNum);
	}
	else
	{
		TextureStore.Reset();
		TextureStore.PackedData.Empty();
		TextureStore.UnpackedData.Empty();
		if (SendTimer_Handle.IsValid())
			GetWorld()->GetTimerManager().ClearTimer(SendTimer_Handle);
		BlobNum = 0;
	}
}

void ARenderTargetReplicationProxy::EndPlay(const EEndPlayReason::Type EndPlayReason)
{
	if (SendTimer_Handle.IsValid())
		GetWorld()->GetTimerManager().ClearTimer(SendTimer_Handle);

	Super::EndPlay(EndPlayReason);
}

//=============================================================================
void ARenderTargetReplicationProxy::GetLifetimeReplicatedProps(TArray< class FLifetimeProperty >& OutLifetimeProps) const
{
	Super::GetLifetimeReplicatedProps(OutLifetimeProps);

	// For properties with special conditions
	FDoRepLifetimeParams PushModelParamsWithCondition{ COND_InitialOnly, REPNOTIFY_OnChanged, /*bIsPushBased=*/true };

	DOREPLIFETIME_WITH_PARAMS_FAST(ARenderTargetReplicationProxy, OwningManager, PushModelParamsWithCondition);
	DOREPLIFETIME_WITH_PARAMS_FAST(ARenderTargetReplicationProxy, OwnersID, PushModelParamsWithCondition);
}

void ARenderTargetReplicationProxy::ReceiveTextureBlob_Implementation(const TArray<uint8>& TextureBlob, int32 LocationInData, int32 BlobNumber)
{
	if (LocationInData + TextureBlob.Num() <= TextureStore.PackedData.Num())
	{
		uint8* MemLoc = TextureStore.PackedData.GetData();
		MemLoc += LocationInData;
		FMemory::Memcpy(MemLoc, TextureBlob.GetData(), TextureBlob.Num());

		//GEngine->AddOnScreenDebugMessage(-1, 5.f, FColor::Orange, FString::Printf(TEXT("Recieved Texture blob, byte count: %i"), TextureBlob.Num()));
	}

	if (BlobNumber == BlobNum)
	{
		// We finished, unpack and display
		if (IsValid(OwningManager))
		{
			OwningManager->bIsLoadingTextureBuffer = false;
			OwningManager->RenderTargetStore = TextureStore;
			TextureStore.Reset();
			TextureStore.PackedData.Empty();
			TextureStore.UnpackedData.Empty();
			//GEngine->AddOnScreenDebugMessage(-1, 5.f, FColor::Orange, FString::Printf(TEXT("Recieved Texture, total byte count: %i"), OwningManager->RenderTargetStore.PackedData.Num()));
			OwningManager->DeCompressRenderTarget2D();
		}
		else
		{
			bWaitingForManager = true;
		}
	}

}

void UVRRenderTargetManager::UpdateRelevancyMap()
{
	AActor* myOwner = GetOwner();

	for (int i = NetRelevancyLog.Num() - 1; i >= 0; i--)
	{
		// Pawnless players keep their proxy (recreating it resends the texture), a destroyed proxy gets recreated below
		if (!IsValid(NetRelevancyLog[i].PC) || NetRelevancyLog[i].PC->IsLocalController() || !IsValid(NetRelevancyLog[i].ReplicationProxy))
		{
			if (IsValid(NetRelevancyLog[i].ReplicationProxy))
			{
				NetRelevancyLog[i].ReplicationProxy->Destroy();
			}

			NetRelevancyLog.RemoveAt(i);
		}
		else
		{
			APlayerController* LogPC = NetRelevancyLog[i].PC.Get();
			bool bStillRelevant = true;

			if (APawn* pawn = LogPC->GetPawn())
			{
				bStillRelevant = myOwner->IsNetRelevantFor(LogPC, pawn, pawn->GetActorLocation());
			}
			else
			{
				// No pawn, use the view target and view point like net relevancy does
				AActor* ViewTarget = LogPC->GetViewTarget();
				FVector ViewLocation = FVector::ZeroVector;
				FRotator ViewRotation = FRotator::ZeroRotator;
				LogPC->GetPlayerViewPoint(ViewLocation, ViewRotation);
				bStillRelevant = myOwner->IsNetRelevantFor(LogPC, ViewTarget ? ViewTarget : LogPC, ViewLocation);
			}

			if (!bStillRelevant)
			{
				NetRelevancyLog[i].bIsRelevant = false;
				NetRelevancyLog[i].bIsDirty = false;
				//NetRelevancyLog.RemoveAt(i);
			}
		}
	}


	bool bHadDirtyActors = false;

	for (FConstPlayerControllerIterator PCIt = GetWorld()->GetPlayerControllerIterator(); PCIt; ++PCIt)
	{
		if (APlayerController* PC = PCIt->Get())
		{
			if (PC->IsLocalController())
				continue;

			if (!PC->HasClientLoadedCurrentWorld())
				continue;

			if (APawn* pawn = PC->GetPawn())
			{

				if (myOwner->IsNetRelevantFor(PC, pawn, pawn->GetActorLocation()))
				{
					FClientRepData* RepData = NetRelevancyLog.FindByPredicate([PC](const FClientRepData& Other)
						{
							return Other.PC == PC;
						});

					if (!RepData)
					{
						FClientRepData ClientRepData;

						FTransform NewTransform = this->GetOwner()->GetActorTransform();
						ARenderTargetReplicationProxy* RenderProxy = GetWorld()->SpawnActorDeferred<ARenderTargetReplicationProxy>(ARenderTargetReplicationProxy::StaticClass(), NewTransform, PC);
						if (RenderProxy)
						{
							RenderProxy->OwnersID = ++OwnerIDCounter;
							RenderProxy->OwningManager = this;
							// Both are divisors in the blob send logic
							RenderProxy->MaxBytesPerSecondRate = FMath::Max(MaxBytesPerSecondRate, 1);
							RenderProxy->TextureBlobSize = FMath::Max(TextureBlobSize, 1);
							UGameplayStatics::FinishSpawningActor(RenderProxy, NewTransform);
						}

						if (RenderProxy)
						{
							RenderProxy->AttachToActor(this->GetOwner(), FAttachmentTransformRules::SnapToTargetIncludingScale);


							ClientRepData.PC = PC;
							ClientRepData.ReplicationProxy = RenderProxy;
							ClientRepData.bIsRelevant = true;
							ClientRepData.bIsDirty = true;
							bHadDirtyActors = true;
							NetRelevancyLog.Add(ClientRepData);
						}
						// Update this client with the new data
					}
					else
					{
						if (!RepData->bIsRelevant)
						{
							RepData->bIsRelevant = true;
							RepData->bIsDirty = true;
							bHadDirtyActors = true;
						}
					}
				}
			}

		}
	}

	if (bHadDirtyActors && bInitiallyReplicateTexture && GetNetMode() != ENetMode::NM_DedicatedServer)
	{
		QueueImageStore();
	}
}

bool UVRRenderTargetManager::DeCompressRenderTarget2D()
{
	if (!IsValid(RenderTarget))
		return false;

	RenderTargetStore.UnPackData();


	int32 Width = RenderTargetStore.Width;
	int32 Height = RenderTargetStore.Height;

	// Must decode to exactly one pixel per texel, the copy into the texture mip below relies on it
	if (Width <= 0 || Height <= 0 || Width > VRRenderTargetMaxReplicatedDimension || Height > VRRenderTargetMaxReplicatedDimension || RenderTargetStore.UnpackedData.Num() != Width * Height)
	{
		UE_LOGF(LogTemp, Warning, "VRRenderTargetManager: discarded a received render target, the data did not decode to the expected size");
		RenderTargetStore.UnpackedData.Reset();
		return false;
	}

	TArray<FColor> FinalColorData;
	FinalColorData.AddUninitialized(RenderTargetStore.UnpackedData.Num());

	uint32 Counter = 0;
	FColor ColorVal;
	ColorVal.A = 0xFF;
	for (uint16 CompColor : RenderTargetStore.UnpackedData)
	{
		ColorVal.R = CompColor << 3;
		ColorVal.G = CompColor >> 5 << 2;
		ColorVal.B = CompColor >> 11 << 3;
		ColorVal.A = 0xFF;
		FinalColorData[Counter++] = ColorVal;
	}

	// Write this to a texture2d
	UTexture2D* RenderBase = UTexture2D::CreateTransient(Width, Height, PF_R8G8B8A8);// RenderTargetStore.PixelFormat);

	if (!RenderBase)
	{
		return false;
	}

	// Switched to a Memcpy instead of byte by byte transer
	uint8* MipData = (uint8*)RenderBase->GetPlatformData()->Mips[0].BulkData.Lock(LOCK_READ_WRITE);
	FMemory::Memcpy(MipData, (void*)FinalColorData.GetData(), FinalColorData.Num() * sizeof(FColor));
	RenderBase->GetPlatformData()->Mips[0].BulkData.Unlock();

	//Setting some Parameters for the Texture and finally returning it
	RenderBase->GetPlatformData()->SetNumSlices(1);
	RenderBase->NeverStream = true;
	RenderBase->SRGB = true;

	RenderBase->UpdateResource();

	// Using this as it saves custom implementation

	UWorld* World = GetWorld();

	// Reference to the Render Target resource
	FTextureRenderTargetResource* RenderTargetResource = RenderTarget->GameThread_GetRenderTargetResource();

	// Retrieve a UCanvas form the world to avoid creating a new one each time
	UCanvas* CanvasToUse = World ? World->GetCanvasForDrawMaterialToRenderTarget() : nullptr;

	if (!RenderTargetResource || !CanvasToUse)
	{
		RenderBase->ReleaseResource();
		RenderBase->MarkAsGarbage();
		return false;
	}

	// Creates a new FCanvas for rendering
	FCanvas RenderCanvas(
		RenderTargetResource,
		nullptr,
		World,
		World->GetFeatureLevel());

	// Setup the canvas with the FCanvas reference
	CanvasToUse->Init(RenderTarget->SizeX, RenderTarget->SizeY, nullptr, &RenderCanvas);
	CanvasToUse->Update();

	if (CanvasToUse)
	{
		FTexture* RenderTextureResource = (RenderBase) ? RenderBase->GetResource() : GWhiteTexture;
		FCanvasTileItem TileItem(FVector2D(0, 0), RenderTextureResource, FVector2D(RenderTarget->SizeX, RenderTarget->SizeY), FVector2D(0, 0), FVector2D(1.f, 1.f), FLinearColor::White);
		TileItem.BlendMode = FCanvas::BlendToSimpleElementBlend(EBlendMode::BLEND_Opaque);
		CanvasToUse->DrawItem(TileItem);


		// Perform the drawing
		RenderCanvas.Flush_GameThread();

		// Cleanup the FCanvas reference, to delete it
		CanvasToUse->Canvas = NULL;
	}

	RenderBase->ReleaseResource();
	RenderBase->MarkAsGarbage();

	return true;
}

void UVRRenderTargetManager::QueueImageStore()
{

	if (!bInitiallyReplicateTexture || !IsValid(RenderTarget) || bIsStoringImage || GetNetMode() == ENetMode::NM_DedicatedServer)
	{
		return;
	}

	// Nothing drawn since the stored snapshot, send that instead of reading the render target back again
	if (!bRenderTargetChangedSinceStore && RenderTargetStore.PackedData.Num() > 0)
	{
		SendStoredImageToDirtyClients();
		return;
	}

	FTextureRenderTargetResource* RenderTargetResource = RenderTarget->GameThread_GetRenderTargetResource();

	if (!RenderTargetResource)
		return;

	TSharedPtr<FVRRenderTargetReadbackRequest, ESPMode::ThreadSafe> Request = MakeShared<FVRRenderTargetReadbackRequest, ESPMode::ThreadSafe>();
	Request->Size = RenderTargetResource->GetSizeXY();

	// Copy to a staging texture that the tick polls, no render thread stall waiting on the GPU
	ENQUEUE_RENDER_COMMAND(VRRenderTargetManager_EnqueueReadback)(
		[Request, RenderTargetResource](FRHICommandListImmediate& RHICmdList)
		{
			FRHITexture* SourceTexture = RenderTargetResource->GetRenderTargetTexture();
			if (!SourceTexture)
			{
				Request->State = FVRRenderTargetReadbackRequest::EState::Failed;
				return;
			}

			Request->PixelFormat = SourceTexture->GetFormat();
			Request->Readback = MakeUnique<FRHIGPUTextureReadback>(TEXT("VRRenderTargetManagerReadback"));
			RHICmdList.Transition(FRHITransitionInfo(SourceTexture, ERHIAccess::Unknown, ERHIAccess::CopySrc));
			Request->Readback->EnqueueCopy(RHICmdList, SourceTexture);
			RHICmdList.Transition(FRHITransitionInfo(SourceTexture, ERHIAccess::CopySrc, ERHIAccess::SRVMask));
		});

	PendingReadback = Request;
	bIsStoringImage = true;

	// Anything drawn from here on is not part of this snapshot
	bRenderTargetChangedSinceStore = false;

	this->SetComponentTickEnabled(true);
}

void UVRRenderTargetManager::ReleasePendingReadback()
{
	if (PendingReadback.IsValid())
	{
		// Released on the render thread after any command still using it
		ENQUEUE_RENDER_COMMAND(VRRenderTargetManager_ReleaseReadback)(
			[Request = MoveTemp(PendingReadback)](FRHICommandListImmediate& RHICmdList) mutable
			{
				Request.Reset();
			});

		PendingReadback.Reset();
	}
}

void UVRRenderTargetManager::SendStoredImageToDirtyClients()
{
	for (int i = NetRelevancyLog.Num() - 1; i >= 0; i--)
	{
		if (NetRelevancyLog[i].bIsDirty && IsValid(NetRelevancyLog[i].PC) && !NetRelevancyLog[i].PC->IsLocalController())
		{
			if (IsValid(NetRelevancyLog[i].ReplicationProxy))
			{
				NetRelevancyLog[i].ReplicationProxy->TextureStore = RenderTargetStore;
				NetRelevancyLog[i].ReplicationProxy->SendInitMessage();
				NetRelevancyLog[i].bIsDirty = false;
			}
		}
	}
}

void UVRRenderTargetManager::TickComponent(float DeltaTime, enum ELevelTick TickType, FActorComponentTickFunction* ThisTickFunction)
{
	Super::TickComponent(DeltaTime, TickType, ThisTickFunction);

	using EReadbackState = FVRRenderTargetReadbackRequest::EState;

	if (!bInitiallyReplicateTexture || !PendingReadback.IsValid() || GetNetMode() == ENetMode::NM_DedicatedServer || PendingReadback->State == EReadbackState::Failed)
	{
		if (PendingReadback.IsValid())
		{
			if (PendingReadback->State == EReadbackState::Failed)
			{
				UE_LOGF(LogTemp, Warning, "VRRenderTargetManager: failed to read back the render target for late joining clients");
			}

			// Nothing was stored, the next request has to read the render target again
			bRenderTargetChangedSinceStore = true;
		}

		ReleasePendingReadback();
		bIsStoringImage = false;
		SetComponentTickEnabled(false);
		return;
	}

	if (PendingReadback->State == EReadbackState::Pending)
	{
		// Ask the render thread to check the staging copy, one poll in flight at a time
		if (!PendingReadback->bPollInFlight.exchange(true))
		{
			ENQUEUE_RENDER_COMMAND(VRRenderTargetManager_PollReadback)(
				[Request = PendingReadback](FRHICommandListImmediate& RHICmdList)
				{
					if (Request->Readback.IsValid() && Request->Readback->IsReady())
					{
						int32 RowPitchInPixels = 0;
						int32 BufferHeight = 0;
						const uint8* Data = static_cast<const uint8*>(Request->Readback->Lock(RowPitchInPixels, &BufferHeight));

						const bool bValidLayout = Data && RowPitchInPixels >= Request->Size.X && (BufferHeight == 0 || BufferHeight >= Request->Size.Y);
						const bool bConverted = bValidLayout && VRRenderTargetReadback::ConvertTo565(Request->PixelFormat, Request->Size.X, Request->Size.Y, Data,
							(uint32)RowPitchInPixels * GPixelFormats[Request->PixelFormat].BlockBytes, Request->Pixels565);

						if (Data)
						{
							Request->Readback->Unlock();
						}

						// Frees the staging texture here on the render thread
						Request->Readback.Reset();
						Request->State = bConverted ? EReadbackState::Complete : EReadbackState::Failed;
					}

					Request->bPollInFlight = false;
				});
		}

		return;
	}

	// Snapshot is ready (already 16bit color), pack and send it
	TSharedPtr<FVRRenderTargetReadbackRequest, ESPMode::ThreadSafe> Request = MoveTemp(PendingReadback);
	bIsStoringImage = false;

	RenderTargetStore.Reset();
	RenderTargetStore.UnpackedData = MoveTemp(Request->Pixels565);
	RenderTargetStore.Width = Request->Size.X;
	RenderTargetStore.Height = Request->Size.Y;
	RenderTargetStore.PixelFormat = Request->PixelFormat;
	RenderTargetStore.PackData();

	SendStoredImageToDirtyClients();
	SetComponentTickEnabled(false);
}

void UVRRenderTargetManager::BeginPlay()
{
	Super::BeginPlay();

	InitRenderTarget();

	if (/*bInitiallyReplicateTexture && */GetNetMode() < ENetMode::NM_Client)
		GetWorld()->GetTimerManager().SetTimer(NetRelevancyTimer_Handle, this, &UVRRenderTargetManager::UpdateRelevancyMap, PollRelevancyTime, true);
}

void UVRRenderTargetManager::EndPlay(const EEndPlayReason::Type EndPlayReason)
{
	Super::EndPlay(EndPlayReason);

	// Handed to the render thread so an in flight readback can't write into freed memory
	ReleasePendingReadback();
	bIsStoringImage = false;

	if (GetNetMode() < ENetMode::NM_Client)
		GetWorld()->GetTimerManager().ClearTimer(NetRelevancyTimer_Handle);

	if(DrawHandle.IsValid())
		GetWorld()->GetTimerManager().ClearTimer(DrawHandle);

	if (RenderTarget)
	{
		RenderTarget->ReleaseResource();
		RenderTarget = nullptr;
	}

	for (FClientRepData& RepData : NetRelevancyLog)
	{
		RepData.PC = nullptr;
		if (IsValid(RepData.ReplicationProxy.Get()))
		{
			RepData.ReplicationProxy->Destroy();
		}

		RepData.ReplicationProxy = nullptr;
	}

}

void UVRRenderTargetManager::InitRenderTarget()
{
	if (this->GetNetMode() == ENetMode::NM_DedicatedServer)
	{
		return; // Dedicated servers cannot handle render targets
	}

	UWorld* World = GetWorld();

	if (RenderTargetWidth > 0 && RenderTargetHeight > 0 && World)
	{
		RenderTarget = NewObject<UCanvasRenderTarget2D>(this);
		if (RenderTarget)
		{
			//NewCanvasRenderTarget->World = World;
			RenderTarget->InitAutoFormat(RenderTargetWidth, RenderTargetHeight);
			RenderTarget->ClearColor = ClearColor;
			RenderTarget->bAutoGenerateMips = false;
			RenderTarget->UpdateResourceImmediate(true);
		}
		else
		{
			RenderTarget = nullptr;
		}
	}
	else
	{
		RenderTarget = nullptr;
	}
}


bool UVRRenderTargetManager::GenerateTrisFromBoxPlaneIntersection(UPrimitiveComponent* PrimToBoxCheck, FTransform WorldTransformOfPlane, const FPlane& LocalProjectionPlane, FVector2D PlaneSize, FColor UVColor, TArray<FCanvasUVTri>& OutTris)
{

	if (!PrimToBoxCheck)
		return false;

	OutTris.Reset();

	FBoxSphereBounds LocalBounds = PrimToBoxCheck->CalcLocalBounds();
	FVector Center = LocalBounds.Origin;
	FVector Extent = LocalBounds.BoxExtent;

	// Transform into plane local space from our localspace
	FTransform LocalTrans = PrimToBoxCheck->GetComponentTransform() * WorldTransformOfPlane.Inverse();

	FVector BoxMin = Center - Extent;
	FVector BoxMax = Center + Extent;

	TArray<FVector> PointList;
	PointList.AddUninitialized(8); // 8 Is number of points on box

	PointList[0] = LocalTrans.TransformPosition(BoxMin);
	PointList[1] = LocalTrans.TransformPosition(BoxMax);
	PointList[2] = LocalTrans.TransformPosition(FVector(BoxMin.X, BoxMin.Y, BoxMax.Z));
	PointList[3] = LocalTrans.TransformPosition(FVector(BoxMin.X, BoxMax.Y, BoxMin.Z));
	PointList[4] = LocalTrans.TransformPosition(FVector(BoxMax.X, BoxMin.Y, BoxMin.Z));
	PointList[5] = LocalTrans.TransformPosition(FVector(BoxMin.X, BoxMax.Y, BoxMax.Z));
	PointList[6] = LocalTrans.TransformPosition(FVector(BoxMax.X, BoxMin.Y, BoxMax.Z));
	PointList[7] = LocalTrans.TransformPosition(FVector(BoxMax.X, BoxMax.Y, BoxMin.Z));

	// List of edges to check, 12 total, 2 points per edge
	int EdgeList[24] =
	{
		0, 3,
		0, 4,
		0, 2,
		2, 5,
		2, 6,
		4, 7,
		4, 6,
		6, 1,
		1, 7,
		1, 5,
		5, 3,
		3, 7
	};

	TArray<FVector2D> IntersectionPoints;

	FVector Intersection;
	float Time;

	FVector2D HalfPlane = PlaneSize / 2.f;
	FVector2D PtCenter = FVector2D::ZeroVector;
	FVector2D NewPt;
	FVector PlanePoint;
	int CenterCount = 0;
	for (int i = 0; i < 24; i += 2)
	{

		if (UKismetMathLibrary::LinePlaneIntersection(PointList[EdgeList[i]], PointList[EdgeList[i + 1]], LocalProjectionPlane, Time, Intersection))
		{
			//DrawDebugSphere(GetWorld(), WorldTransformOfPlane.TransformPosition(Intersection), 2.f, 32.f, FColor::Black);
			PlanePoint = Intersection;

			if (IsValid(RenderTarget))
			{
				NewPt.X = ((PlanePoint.X + HalfPlane.X) / PlaneSize.X) * RenderTarget->SizeX;
				NewPt.Y = ((PlanePoint.Y + HalfPlane.Y) / PlaneSize.Y) * RenderTarget->SizeY;
			}
			else
			{
				NewPt.X = ((PlanePoint.X + HalfPlane.X) / PlaneSize.X) * RenderTargetWidth;
				NewPt.Y = ((PlanePoint.Y + HalfPlane.Y) / PlaneSize.Y) * RenderTargetHeight;
			}

			IntersectionPoints.Add(NewPt);
			PtCenter += NewPt;
			CenterCount++;
		}
	}

	if (IntersectionPoints.Num() <= 2)
	{
		return false;
	}

	// Get our center value
	PtCenter /= CenterCount;

	// Sort the points clockwise
	struct FPointSortCompare
	{
	public:
		FVector2D CenterPoint;
		FPointSortCompare(const FVector2D& InCenterPoint)
			: CenterPoint(InCenterPoint)
		{

		}

		FORCEINLINE bool operator()(const FVector2D& A, const FVector2D& B) const
		{
			if (A.X - CenterPoint.X >= 0 && B.X - CenterPoint.X < 0)
				return true;
			if (A.X - CenterPoint.X < 0 && B.X - CenterPoint.X >= 0)
				return false;
			if (A.X - CenterPoint.X == 0 && B.X - CenterPoint.X == 0) {
				if (A.Y - CenterPoint.Y >= 0 || B.Y - CenterPoint.Y >= 0)
					return A.Y > B.Y;
				return B.Y > A.Y;
			}

			// compute the cross product of vectors (center -> a) x (center -> b)
			const double det = (A.X - CenterPoint.X) * (B.Y - CenterPoint.Y) - (B.X - CenterPoint.X) * (A.Y - CenterPoint.Y);
			if (det < 0)
				return true;
			if (det > 0)
				return false;

			// points a and b are on the same line from the center
			// check which point is closer to the center
			const double d1 = (A.X - CenterPoint.X) * (A.X - CenterPoint.X) + (A.Y - CenterPoint.Y) * (A.Y - CenterPoint.Y);
			const double d2 = (B.X - CenterPoint.X) * (B.X - CenterPoint.X) + (B.Y - CenterPoint.Y) * (B.Y - CenterPoint.Y);
			return d1 > d2;
		}
	};

	IntersectionPoints.Sort(FPointSortCompare(PtCenter));

	FCanvasUVTri Tri;
	Tri.V0_Color = UVColor;
	Tri.V1_Color = UVColor;
	Tri.V2_Color = UVColor;

	OutTris.Reserve(IntersectionPoints.Num() - 2);

	// Now that we have our sorted list, we can generate a tri map from it, just doing a Fan from first to last
	for (int i = 1; i < IntersectionPoints.Num() - 1; i++)
	{
		Tri.V0_Pos = IntersectionPoints[0];
		Tri.V1_Pos = IntersectionPoints[i];
		Tri.V2_Pos = IntersectionPoints[i + 1];

		OutTris.Add(Tri);
	}

	return true;
}

void FBPVRReplicatedTextureStore::PackData()
{
	if (UnpackedData.Num() > 0)
	{
		TArray<uint8> TmpPacked;
		RLE_Funcs::RLEEncodeBuffer<uint16>(UnpackedData.GetData(), UnpackedData.Num(), &TmpPacked);
		UnpackedData.Reset();

		if (TmpPacked.Num() > 512)
		{
			FArchiveSaveCompressedProxy Compressor(PackedData, NAME_Zlib, COMPRESS_BiasSpeed);
			Compressor << TmpPacked;
			Compressor.Flush();
			bIsZipped = true;
		}
		else
		{
			PackedData = TmpPacked;
			bIsZipped = false;
		}
	}
}


void FBPVRReplicatedTextureStore::UnPackData()
{
	if (PackedData.Num() > 0)
	{

		// Never decode past the texture size, a corrupt stream is then rejected by the size check in DeCompressRenderTarget2D
		const uint32 MaxDecodeCount = (uint32)FMath::Min<uint64>((uint64)Width * (uint64)Height, MAX_uint32);

		if (bIsZipped)
		{
			TArray<uint8> RLEEncodedData;
			FArchiveLoadCompressedProxy DataArchive(PackedData, NAME_Zlib);
			DataArchive << RLEEncodedData;

			if (DataArchive.IsError())
			{
				UnpackedData.Reset();
			}
			else
			{
				RLE_Funcs::RLEDecodeLine<uint16>(&RLEEncodedData, &UnpackedData, true, MaxDecodeCount);
			}
		}
		else
		{
			RLE_Funcs::RLEDecodeLine<uint16>(&PackedData, &UnpackedData, true, MaxDecodeCount);
		}

		PackedData.Reset();
	}
}

/** Network serialization */
// Doing a custom NetSerialize here because this is sent via RPCs and should change on every update
bool FBPVRReplicatedTextureStore::NetSerialize(FArchive& Ar, class UPackageMap* Map, bool& bOutSuccess)
{
	bOutSuccess = true;

	Ar.SerializeBits(&bIsZipped, 1);
	Ar.SerializeIntPacked(Width);
	Ar.SerializeIntPacked(Height);
	Ar.SerializeBits(&PixelFormat, 8);

	Ar << PackedData;

	return bOutSuccess;
}


// BEGIN RLE FUNCTIONS ///

// Followed by a count of the following voxels
template <typename DataType>
void RLE_Funcs::RLEDecodeLine(TArray<uint8>* LineToDecode, TArray<DataType>* DecodedLine, bool bCompressed, uint32 MaxDecodedNum)
{
	if (!LineToDecode || !DecodedLine)
		return;

	RLEDecodeLine(LineToDecode->GetData(), LineToDecode->Num(), DecodedLine, bCompressed, MaxDecodedNum);
}

// Followed by a count of the following voxels
// Bounds checked against the input and MaxDecodedNum, a malformed stream stops decoding early (callers validate the final size)
template <typename DataType>
void RLE_Funcs::RLEDecodeLine(const uint8* LineToDecode, uint32 Num, TArray<DataType>* DecodedLine, bool bCompressed, uint32 MaxDecodedNum)
{
	if (!LineToDecode || !DecodedLine)
		return;

	const uint32 incr = sizeof(DataType);

	if (!bCompressed)
	{
		const uint32 Count = FMath::Min<uint32>(Num / incr, MaxDecodedNum);
		DecodedLine->Empty(Count);
		DecodedLine->AddUninitialized(Count);
		FMemory::Memcpy(DecodedLine->GetData(), LineToDecode, Count * incr);
		return;
	}

	const uint8* loc = LineToDecode;
	const uint8* EndLoc = LineToDecode + Num;

	DataType ValToWrite{};

	DecodedLine->Empty();

	while (loc < EndLoc)
	{
		const uint8 RLE_FLAG = *loc >> 4; // Get the RLE flag from the first 4 bits of the first byte

		// Flags 1-9: compressed / not compressed / continue run, each with a 1, 2 or 3 byte header (4 bit flag + 4/12/20 bit length - 1)
		if (RLE_FLAG < RLE_Flags::RLE_CompressedByte || RLE_FLAG > RLE_Flags::RLE_ContinueRun24)
		{
			// Unknown flag, the stream is corrupt
			break;
		}

		const uint32 HeaderBytes = ((RLE_FLAG - 1) % 3) + 1;
		if ((uint32)(EndLoc - loc) < HeaderBytes)
		{
			break;
		}

		uint32 Length = 0;
		if (HeaderBytes == 1)
		{
			Length = (uint32)(*loc & 0x0F) + 1;
		}
		else if (HeaderBytes == 2)
		{
			Length = (((uint32)(*loc & 0x0F)) << 8 | (uint32)loc[1]) + 1;
		}
		else
		{
			Length = (((uint32)(*loc & 0x0F)) << 16 | ((uint32)loc[1]) << 8 | (uint32)loc[2]) + 1;
		}
		loc += HeaderBytes;

		if ((uint64)DecodedLine->Num() + Length > (uint64)MaxDecodedNum)
		{
			break;
		}

		const uint32 RunType = (RLE_FLAG - 1) / 3; // 0 = compressed run, 1 = not compressed, 2 = continue previous run

		if (RunType == 1)
		{
			if ((uint64)(EndLoc - loc) < (uint64)Length * incr)
			{
				break;
			}

			const int32 origLoc = DecodedLine->AddUninitialized(Length);
			FMemory::Memcpy(DecodedLine->GetData() + origLoc, loc, Length * incr);
			loc += Length * incr;
		}
		else
		{
			if (RunType == 0)
			{
				if ((uint32)(EndLoc - loc) < incr)
				{
					break;
				}

				FMemory::Memcpy(&ValToWrite, loc, incr);
				loc += incr;
			}

			const int32 origLoc = DecodedLine->AddUninitialized(Length);
			DataType* WritePtr = DecodedLine->GetData() + origLoc;
			for (uint32 i = 0; i < Length; i++)
			{
				WritePtr[i] = ValToWrite;
			}
		}
	}
}

template <typename DataType>
bool RLE_Funcs::RLEEncodeLine(TArray<DataType>* LineToEncode, TArray<uint8>* EncodedLine)
{
	return RLEEncodeBuffer<DataType>(LineToEncode->GetData(), LineToEncode->Num(), EncodedLine);
}

void RLE_Funcs::RLEWriteContinueFlag(uint32 count, uint8** loc)
{
	if (count <= 16)
	{
		**loc = (((uint8)RLE_Flags::RLE_ContinueRunByte << 4) | ((uint8)count - 1));
		(*loc)++;
	}
	else if (count <= 4096)
	{
		uint16 val = ((((uint16)RLE_Flags::RLE_ContinueRunShort) << 12) | ((uint16)count - 1));
		**loc = val >> 8;
		(*loc)++;
		**loc = (uint8)val;
		(*loc)++;
	}
	else
	{
		uint32 val = ((((uint32)RLE_Flags::RLE_ContinueRun24) << 20) | ((uint32)count - 1));
		**loc = (uint8)(val >> 16);
		(*loc)++;
		**loc = (uint8)(val >> 8);
		(*loc)++;
		**loc = (uint8)val;
		(*loc)++;
	}
}

template <typename DataType>
void RLE_Funcs::RLEWriteRunFlag(uint32 count, uint8** loc, TArray<DataType>& Data, bool bCompressed)
{

	if (count <= 16)
	{
		uint8 val;
		if (bCompressed)
			val = ((((uint8)RLE_Flags::RLE_CompressedByte) << 4) | ((uint8)count - 1));
		else
			val = ((((uint8)RLE_Flags::RLE_NotCompressedByte) << 4) | ((uint8)count - 1));

		**loc = val;
		(*loc)++;
	}
	else if (count <= 4096)
	{
		uint16 val;
		if (bCompressed)
			val = ((((uint16)RLE_Flags::RLE_CompressedShort) << 12) | ((uint16)count - 1));
		else
			val = ((((uint16)RLE_Flags::RLE_NotCompressedShort) << 12) | ((uint16)count - 1));

		**loc = (uint8)(val >> 8);
		(*loc)++;
		**loc = (uint8)val;
		(*loc)++;
	}
	else
	{
		uint32 val;
		if (bCompressed)
			val = ((((uint32)RLE_Flags::RLE_Compressed24) << 20) | ((uint32)count - 1));
		else
			val = ((((uint32)RLE_Flags::RLE_NotCompressed24) << 20) | ((uint32)count - 1));

		**loc = (uint8)(val >> 16);
		(*loc)++;
		**loc = (uint8)(val >> 8);
		(*loc)++;
		**loc = (uint8)(val);
		(*loc)++;
	}

	FMemory::Memcpy(*loc, Data.GetData(), Data.Num() * sizeof(DataType));
	*loc += Data.Num() * sizeof(DataType);
	Data.Empty(256);
}


template <typename DataType>
bool RLE_Funcs::RLEEncodeBuffer(DataType* BufferToEncode, uint32 EncodeLength, TArray<uint8>* EncodedLine)
{
	uint32 OrigNum = EncodeLength;//LineToEncode->Num();
	uint8 incr = sizeof(DataType);
	uint32 MAX_COUNT = 1048576; // Max of 2.5 bytes as 0.5 bytes is used for control flags

	EncodedLine->Empty((OrigNum * sizeof(DataType)) + (OrigNum * (sizeof(short))));
	// Reserve enough memory to account for a perfectly bad situation (original size + 3 bytes per max array value)
	// Remove the remaining later with RemoveAt() and a count
	EncodedLine->AddUninitialized((OrigNum * sizeof(DataType)) + ((OrigNum / MAX_COUNT * 3)));

	DataType* First = BufferToEncode;// LineToEncode->GetData();
	DataType Last;
	uint32 RunCount = 0;

	uint8* loc = EncodedLine->GetData();
	//uint8 * countLoc = NULL;

	bool bInRun = false;
	bool bWroteStart = false;
	bool bContinueRun = false;

	TArray<DataType> TempBuffer;
	TempBuffer.Reserve(256);
	uint32 TempCount = 0;

	Last = *First;
	First++;

	for (uint32 i = 0; i < OrigNum - 1; i++, First++)
	{
		if (Last == *First)
		{
			if (bWroteStart && !bInRun)
			{
				RLE_Funcs::RLEWriteRunFlag(TempCount, &loc, TempBuffer, false);
				bWroteStart = false;
			}

			if (bInRun && /**countLoc*/TempCount < MAX_COUNT)
			{
				TempCount++;

				if (TempCount == MAX_COUNT)
				{
					// Write run byte
					if (bContinueRun)
					{
						RLE_Funcs::RLEWriteContinueFlag(TempCount, &loc);
					}
					else
						RLE_Funcs::RLEWriteRunFlag(TempCount, &loc, TempBuffer, true);

					bContinueRun = true;
					TempCount = 0;
				}
			}
			else
			{
				bInRun = true;
				bWroteStart = false;
				bContinueRun = false;

				TempBuffer.Add(Last);
				TempCount = 1;
			}

			// Begin Run Here
		}
		else if (bInRun)
		{
			bInRun = false;

			if (bContinueRun)
			{
				TempCount++;
				RLE_Funcs::RLEWriteContinueFlag(TempCount, &loc);
			}
			else
			{
				TempCount++;
				RLE_Funcs::RLEWriteRunFlag(TempCount, &loc, TempBuffer, true);
			}

			bContinueRun = false;
		}
		else
		{
			if (bWroteStart && TempCount/**countLoc*/ < MAX_COUNT)
			{
				TempCount++;
				TempBuffer.Add(Last);
			}
			else if (bWroteStart && TempCount == MAX_COUNT)
			{
				RLE_Funcs::RLEWriteRunFlag(TempCount, &loc, TempBuffer, false);

				bWroteStart = true;
				TempBuffer.Add(Last);
				TempCount = 1;
			}
			else
			{
				TempBuffer.Add(Last);
				TempCount = 1;
				//*countLoc = 1;

				bWroteStart = true;
			}
		}

		Last = *First;
	}

	// Finish last num
	if (bInRun)
	{
		if (TempCount <= MAX_COUNT)
		{
			if (TempCount == MAX_COUNT)
			{
				// Write run byte
				RLE_Funcs::RLEWriteRunFlag(TempCount, &loc, TempBuffer, true);
				bContinueRun = true;
			}

			if (bContinueRun)
			{
				TempCount++;
				RLE_Funcs::RLEWriteContinueFlag(TempCount, &loc);
			}
			else
			{
				TempCount++;
				RLE_Funcs::RLEWriteRunFlag(TempCount, &loc, TempBuffer, true);
			}
		}

		// Begin Run Here
	}
	else
	{
		if (bWroteStart && TempCount/**countLoc*/ <= MAX_COUNT)
		{
			if (TempCount/**countLoc*/ == MAX_COUNT)
			{
				// Write run byte
				RLE_Funcs::RLEWriteRunFlag(TempCount, &loc, TempBuffer, false);
				TempCount = 0;
			}

			TempCount++;
			TempBuffer.Add(Last);
			RLE_Funcs::RLEWriteRunFlag(TempCount, &loc, TempBuffer, false);
		}
	}

	// Resize the out array to fit compressed contents
	uint32 Wrote = loc - EncodedLine->GetData();
	EncodedLine->RemoveAt(Wrote, EncodedLine->Num() - Wrote, EAllowShrinking::Yes);

	// If the compression performed worse than the original file size, throw the results array and use the original instead.
	// This will almost never happen with voxels but can so should be accounted for.

	return true;
	// Skipping non compressed for now, the overhead is so low that it isn't worth supporting since the last revision
	/*
	if (Wrote > OrigNum * incr)
	{
		EncodedLine->Empty(OrigNum * incr);
		EncodedLine->AddUninitialized(OrigNum * incr);
		FMemory::Memcpy(EncodedLine->GetData(), BufferToEncode, OrigNum * incr);
		return false; // Return that there was no compression, so the decoder can receive it later
	}
	else
		return true;
		*/
}

template<int32 ScaleFactor, int32 MaxBitsPerComponent>
bool WritePackedVector2D(FVector2D Value, FArchive& Ar)	// Note Value is intended to not be a reference since we are scaling it before serializing!
{
	check(Ar.IsSaving());

	// Scale vector by quant factor first
	Value *= ScaleFactor;

	// Nan Check
	if (Value.ContainsNaN())
	{
		logOrEnsureNanError(TEXT("WritePackedVector2D: Value contains NaN, clearing for safety."));
		FVector2D	Dummy(0, 0);
		WritePackedVector2D<ScaleFactor, MaxBitsPerComponent>(Dummy, Ar);
		return false;
	}

	float MinV = -1073741824.0f;
	float MaxV = 1073741760.0f;

	// Some platforms have RoundToInt implementations that essentially reduces the allowed inputs to 2^31.
	const FVector2D ClampedValue = FVector2D(FMath::Clamp(Value.X, MinV, MaxV), FMath::Clamp(Value.Y, MinV, MaxV));
	bool bClamp = ClampedValue != Value;

	// Do basically FVector::SerializeCompressed
	int32 IntX = FMath::RoundToInt(ClampedValue.X);
	int32 IntY = FMath::RoundToInt(ClampedValue.Y);

	uint32 Bits = FMath::Clamp<uint32>(FMath::CeilLogTwo(1 + FMath::Max(FMath::Abs(IntX), FMath::Abs(IntY))), 1, MaxBitsPerComponent) - 1;

	// Serialize how many bits each component will have
	Ar.SerializeInt(Bits, MaxBitsPerComponent);

	int32  Bias = 1 << (Bits + 1);
	uint32 Max = 1 << (Bits + 2);
	uint32 DX = IntX + Bias;
	uint32 DY = IntY + Bias;

	if (DX >= Max) { bClamp = true; DX = static_cast<int32>(DX) > 0 ? Max - 1 : 0; }
	if (DY >= Max) { bClamp = true; DY = static_cast<int32>(DY) > 0 ? Max - 1 : 0; }

	Ar.SerializeInt(DX, Max);
	Ar.SerializeInt(DY, Max);

	return !bClamp;
}

template<uint32 ScaleFactor, int32 MaxBitsPerComponent>
bool ReadPackedVector2D(FVector2D& Value, FArchive& Ar)
{
	uint32 Bits = 0;

	// Serialize how many bits each component will have
	Ar.SerializeInt(Bits, MaxBitsPerComponent);

	int32  Bias = 1 << (Bits + 1);
	uint32 Max = 1 << (Bits + 2);
	uint32 DX = 0;
	uint32 DY = 0;

	Ar.SerializeInt(DX, Max);
	Ar.SerializeInt(DY, Max);


	float fact = (float)ScaleFactor;

	Value.X = (float)(static_cast<int32>(DX) - Bias) / fact;
	Value.Y = (float)(static_cast<int32>(DY) - Bias) / fact;

	return true;
}

bool FRenderManagerOperation::NetSerialize(FArchive& Ar, class UPackageMap* Map, bool& bOutSuccess)
{
	bOutSuccess = true;

	Ar.SerializeIntPacked(OwnerID);
	Ar.SerializeBits(&OperationType, 3);

	switch (OperationType)
	{
	case ERenderManagerOperationType::Op_LineDraw:
	{
		Ar << Color;
		Ar.SerializeIntPacked(Thickness);

		if (Ar.IsSaving())
		{
			bOutSuccess &= WritePackedVector2D<1, 20>(P1, Ar);
			bOutSuccess &= WritePackedVector2D<1, 20>(P2, Ar);
		}
		else
		{
			ReadPackedVector2D<1, 20>(P1, Ar);
			ReadPackedVector2D<1, 20>(P2, Ar);
		}
	}break;
	case ERenderManagerOperationType::Op_TexDraw:
	{
		Ar << Texture;

		if (Ar.IsSaving())
		{
			bOutSuccess &= WritePackedVector2D<1, 20>(P1, Ar);
		}
		else
		{
			ReadPackedVector2D<1, 20>(P1, Ar);
		}
	}break;
	case ERenderManagerOperationType::Op_TriDraw:
	{
		Ar << Color;
		Ar << Material;

		uint32 ArrayCt = Tris.Num();
		Ar.SerializeIntPacked(ArrayCt);

		if (Ar.IsLoading())
		{
			Tris.Reset(ArrayCt);
			Tris.AddUninitialized(ArrayCt);

			FRenderManagerTri TriTemp;
			for (uint32 i = 0; i < ArrayCt; ++i)
			{
				ReadPackedVector2D<1, 20>(TriTemp.P1, Ar);
				ReadPackedVector2D<1, 20>(TriTemp.P2, Ar);
				ReadPackedVector2D<1, 20>(TriTemp.P3, Ar);
				Tris[i] = TriTemp;
			}
		}
		else
		{
			for (uint32 i = 0; i < ArrayCt; ++i)
			{
				WritePackedVector2D<1, 20>(Tris[i].P1, Ar);
				WritePackedVector2D<1, 20>(Tris[i].P2, Ar);
				WritePackedVector2D<1, 20>(Tris[i].P3, Ar);
			}
		}

	}break;
	}

	return bOutSuccess;
}

// SERIALIZER SETUP FOR IRIS
namespace UE::Net
{
	struct alignas(8) FQuantizedRenderTargetTextureStoreData
	{
		uint32 Width;
		uint32 Height;
		uint32 bIsZipped;
		
		// I don't think people are going to go over the 512 default generally, and def shouldn't hit 2048
		// We'll accept the slightly larger memory usage as this isn't a common operation
		//static constexpr uint32 MaxBlobStorage = 2048;
		//, AllocationPolicies::TInlinedElementAllocationPolicy<MaxBlobStorage>
		typedef FNetSerializerArrayStorage<uint8> DataStorage;
		DataStorage Data;
	};
}

template <> struct TIsPODType<UE::Net::FQuantizedRenderTargetTextureStoreData> { enum { Value = true }; };

namespace UE::Net
{

	// -----------------------------------------------------------------------------
	// Iris serializer for FBPVRReplicatedTextureStore
	// -----------------------------------------------------------------------------
	struct FBPVRReplicatedTextureStoreNetSerializer
	{
		// Version is required. 
		static constexpr uint32 Version = 0;

		//Set to false when a same value delta compression method is undesirable, for example when the serializer only writes a single bit for the state. 
		static constexpr bool bUseDefaultDelta = true;
		// Not doing delta, the majority of the time a single bit (bool) controls the serialization of the entirity

		static constexpr bool bHasDynamicState = true;

		class FNetSerializerRegistryDelegates final : private UE::Net::FNetSerializerRegistryDelegates
		{
		public:
			virtual ~FNetSerializerRegistryDelegates();

		private:
			virtual void OnPreFreezeNetSerializerRegistry() override;
			//virtual void OnPostFreezeNetSerializerRegistry() override;
		};

		inline static FBPVRReplicatedTextureStoreNetSerializer::FNetSerializerRegistryDelegates NetSerializerRegistryDelegates;

		typedef FBPVRReplicatedTextureStore SourceType;
		typedef FQuantizedRenderTargetTextureStoreData QuantizedType;
		typedef FBPVRReplicatedTextureStoreSerializerConfig ConfigType;
		inline static const ConfigType DefaultConfig;

		  // Called to create a "quantized snapshot" of the struct
		static void Quantize(FNetSerializationContext& Context, const FNetQuantizeArgs& Args)
		{
			// Actually do the real quantization step here next instead of just in serialize, will save on memory overall
			const SourceType& Source = *reinterpret_cast<const SourceType*>(Args.Source);
			QuantizedType& Target = *reinterpret_cast<QuantizedType*>(Args.Target);
		
			Target.bIsZipped = Source.bIsZipped ? 1 : 0;
			Target.Width = Source.Width;
			Target.Height = Source.Height;

			Target.Data.AdjustSize(Context, Source.PackedData.Num());

			if (Target.Data.Num() > 0)
			{
				FMemory::Memcpy(Target.Data.GetData(), Source.PackedData.GetData(), Target.Data.Num());
			}
		}

		// Called to apply the quantized snapshot back to gameplay memory
		static void Dequantize(FNetSerializationContext& Context, const FNetDequantizeArgs& Args)
		{
			const QuantizedType& Source = *reinterpret_cast<const QuantizedType*>(Args.Source);
			SourceType& Target = *reinterpret_cast<SourceType*>(Args.Target);

			Target.bIsZipped = Source.bIsZipped != 0;
			Target.Width = Source.Width;
			Target.Height = Source.Height;
			
			//Target.Size = Source.PackedData.Num();
			Target.PackedData.Reset(Source.Data.Num());
					
			if (Source.Data.Num() > 0)
			{
				Target.PackedData.AddUninitialized(Source.Data.Num());
				FMemory::Memcpy(Target.PackedData.GetData(), Source.Data.GetData(), Source.Data.Num());
			}
		}

		// Serialize into bitstream
		static void Serialize(FNetSerializationContext& Context, const FNetSerializeArgs& Args)
		{
			const QuantizedType& Source = *reinterpret_cast<const QuantizedType*>(Args.Source);
			FNetBitStreamWriter* Writer = Context.GetBitStreamWriter();

			Writer->WriteBits(Source.bIsZipped, 1);
			Writer->WriteBits(Source.Width, 32);
			Writer->WriteBits(Source.Height, 32);

			// Write array size first
			uint32 Size = Source.Data.Num();
			Writer->WriteBits(Size, 32);

			if (Size > 0)
			{
				Writer->WriteBitStream((uint32*)Source.Data.GetData(), 0, Source.Data.Num() * 8);
			}
		}

		// Deserialize from bitstream
		static void Deserialize(FNetSerializationContext& Context, const FNetDeserializeArgs& Args)
		{
			QuantizedType& Target = *reinterpret_cast<QuantizedType*>(Args.Target);
			FNetBitStreamReader* Reader = Context.GetBitStreamReader();

			Target.bIsZipped = Reader->ReadBits(1);
			Target.Width = Reader->ReadBits(32);
			Target.Height = Reader->ReadBits(32);

			uint32 Size = Reader->ReadBits(32);
			Target.Data.AdjustSize(Context, Size);

			if (Size > 0)
			{
				Reader->ReadBitStream((uint32*)Target.Data.GetData(), Target.Data.Num() * 8);
			}
		}

		// Compare two instances to see if they differ
		static bool IsEqual(FNetSerializationContext& Context, const FNetIsEqualArgs& Args)
		{
			// This struct is never stored, it is only packed and sent once to catch a client up
			return false;
		}

		static void CloneDynamicState(FNetSerializationContext& Context, const FNetCloneDynamicStateArgs& Args)
		{
			const QuantizedType* Source = reinterpret_cast<const QuantizedType*>(Args.Source);
			QuantizedType* Target = reinterpret_cast<QuantizedType*>(Args.Target);

			// copy small fields
			Target->bIsZipped = Source->bIsZipped;
			Target->Width = Source->Width;
			Target->Height = Source->Height;

			Target->Data.Clone(Context, Source->Data);
		}

		static void FreeDynamicState(FNetSerializationContext& Context, const FNetFreeDynamicStateArgs& Args)
		{
			QuantizedType& Target = *reinterpret_cast<QuantizedType*>(Args.Source);
			Target.Data.Free(Context);
		}
	};
}

namespace UE::Net
{

	struct alignas(8)  FQuantizedTriData
	{
		uint16 P1[2];
		uint16 P2[2];
		uint16 P3[2];
	};

	// TODO check on this if it changes over time.....
	// Really needs to be a macro for getting struct sizes outside of the private files....
	struct FQuantizedSoftObjectRef
	{
		alignas(8) uint8 Storage[64]; // Iris’ FSoftObjectNetSerializerQuantizedType is 48 bytes
		// Keeping some overhead
	};

	struct alignas(8)  FQuantizedRenderManagerOperationData
	{
		uint32 OwnerID;
		uint8 OperationType;
		uint32 Color;
		uint16 P1[2];
		uint16 P2[2];
		uint32 Thickness;

		typedef FNetSerializerArrayStorage<FQuantizedTriData> TriStorage;
		TriStorage Tris;

		//String data
		FQuantizedSoftObjectRef Texture;
		FQuantizedSoftObjectRef Material;
	};
}

template <> struct TIsPODType<UE::Net::FQuantizedRenderManagerOperationData> { enum { Value = true }; };

namespace UE::Net
{

	// -----------------------------------------------------------------------------
	// Iris serializer for FRenderManagerOperation
	// -----------------------------------------------------------------------------
	struct FRenderManagerOperationNetSerializer
	{
		inline static const FSoftObjectNetSerializerConfig ObjectPtrNetSerializerConfig;

		inline static const FNetSerializerConfig* FObjectPtrSerializerConfigPtr = &ObjectPtrNetSerializerConfig;
		inline static const FNetSerializer* FObjectPtrNetSerializerPtr;

		// Version is required. 
		static constexpr uint32 Version = 0;

		//Set to false when a same value delta compression method is undesirable, for example when the serializer only writes a single bit for the state. 
		static constexpr bool bUseDefaultDelta = true;
		// Not doing delta, the majority of the time a single bit (bool) controls the serialization of the entirity

		static constexpr bool bHasDynamicState = true;

		// Texture / Material soft references can be sent as object references, Iris needs them reported
		static constexpr bool bHasCustomNetReference = true;

		class FNetSerializerRegistryDelegates final : private UE::Net::FNetSerializerRegistryDelegates
		{
		public:
			virtual ~FNetSerializerRegistryDelegates();

			void InitNetSerializer()
			{
				FRenderManagerOperationNetSerializer::FObjectPtrNetSerializerPtr = &UE_NET_GET_SERIALIZER(FSoftObjectNetSerializer);
			}

		private:
			virtual void OnPreFreezeNetSerializerRegistry() override;
			//virtual void OnPostFreezeNetSerializerRegistry() override;
		};

		inline static FRenderManagerOperationNetSerializer::FNetSerializerRegistryDelegates NetSerializerRegistryDelegates;

		typedef FRenderManagerOperation SourceType;
		typedef FQuantizedRenderManagerOperationData QuantizedType;
		typedef FRenderManagerOperationSerializerConfig ConfigType;
		inline static const ConfigType DefaultConfig;

		// Called to create a "quantized snapshot" of the struct
		static void Quantize(FNetSerializationContext& Context, const FNetQuantizeArgs& Args)
		{
			// Actually do the real quantization step here next instead of just in serialize, will save on memory overall
			const SourceType& Source = *reinterpret_cast<const SourceType*>(Args.Source);
			QuantizedType& Target = *reinterpret_cast<QuantizedType*>(Args.Target);

			Target.OwnerID = Source.OwnerID;
			ReleaseStaleDynamicState(Context, Target, (uint8)Source.OperationType);
			Target.OperationType = (uint8)Source.OperationType;


			switch ((ERenderManagerOperationType)Source.OperationType)
			{
			case ERenderManagerOperationType::Op_LineDraw:
			{
				// Color
				uint8* ColorPtr = ((uint8*)&Target.Color);
				ColorPtr[0] = Source.Color.R;
				ColorPtr[1] = Source.Color.G;
				ColorPtr[2] = Source.Color.B;
				ColorPtr[3] = Source.Color.A;

				// Thickness
				Target.Thickness = Source.Thickness;

				//P 1  1, 20
				//P 2  2, 20
				Target.P1[0] = (uint16)GetCompressedFloat<10000, 16>(Source.P1.X);
				Target.P1[1] = (uint16)GetCompressedFloat<10000, 16>(Source.P1.Y);
				Target.P2[0] = (uint16)GetCompressedFloat<10000, 16>(Source.P2.X);
				Target.P2[1] = (uint16)GetCompressedFloat<10000, 16>(Source.P2.Y);

			}break;

			case ERenderManagerOperationType::Op_TexDraw:
			{
				// Texture
				const FNetSerializer* ObjSerializer = FObjectPtrNetSerializerPtr;
				const FNetSerializerConfig* ObjSerializerConfig = FObjectPtrSerializerConfigPtr;

				//Target.Texture
				FNetQuantizeArgs MemberArgsObj = Args;
				MemberArgsObj.NetSerializerConfig = NetSerializerConfigParam(ObjSerializerConfig);
				MemberArgsObj.Source = NetSerializerValuePointer(&Source.Texture);
				MemberArgsObj.Target = NetSerializerValuePointer(&Target.Texture);
				ObjSerializer->Quantize(Context, MemberArgsObj);

				// P1 1, 20
				Target.P1[0] = (uint16)GetCompressedFloat<10000, 16>(Source.P1.X);
				Target.P1[1] = (uint16)GetCompressedFloat<10000, 16>(Source.P1.Y);

			}break;

			case ERenderManagerOperationType::Op_TriDraw:
			{
				// Color
				uint8* ColorPtr = ((uint8*)&Target.Color);
				ColorPtr[0] = Source.Color.R;
				ColorPtr[1] = Source.Color.G;
				ColorPtr[2] = Source.Color.B;
				ColorPtr[3] = Source.Color.A;

				// Material
				const FNetSerializer* ObjSerializer = FObjectPtrNetSerializerPtr;
				const FNetSerializerConfig* ObjSerializerConfig = FObjectPtrSerializerConfigPtr;

				//Target.Material
				FNetQuantizeArgs MemberArgsObj = Args;
				MemberArgsObj.NetSerializerConfig = NetSerializerConfigParam(ObjSerializerConfig);
				MemberArgsObj.Source = NetSerializerValuePointer(&Source.Material);
				MemberArgsObj.Target = NetSerializerValuePointer(&Target.Material);
				ObjSerializer->Quantize(Context, MemberArgsObj);

				// Tris
				Target.Tris.AdjustSize(Context, Source.Tris.Num());
				FQuantizedTriData* TargetTriData = Target.Tris.GetData();

				if (Target.Tris.Num() > 0)
				{
					for (uint32 i = 0; i < Target.Tris.Num(); ++i)
					{
						TargetTriData[i].P1[0] = (uint16)GetCompressedFloat<10000, 16>(Source.Tris[i].P1.X);
						TargetTriData[i].P1[1] = (uint16)GetCompressedFloat<10000, 16>(Source.Tris[i].P1.Y);
						TargetTriData[i].P2[0] = (uint16)GetCompressedFloat<10000, 16>(Source.Tris[i].P2.X);
						TargetTriData[i].P2[1] = (uint16)GetCompressedFloat<10000, 16>(Source.Tris[i].P2.Y);
						TargetTriData[i].P3[0] = (uint16)GetCompressedFloat<10000, 16>(Source.Tris[i].P3.X);
						TargetTriData[i].P3[1] = (uint16)GetCompressedFloat<10000, 16>(Source.Tris[i].P3.Y);
					}
				}

			}break;
			}
		}

		// Called to apply the quantized snapshot back to gameplay memory
		static void Dequantize(FNetSerializationContext& Context, const FNetDequantizeArgs& Args)
		{
			const QuantizedType& Source = *reinterpret_cast<const QuantizedType*>(Args.Source);
			SourceType& Target = *reinterpret_cast<SourceType*>(Args.Target);

			Target.OwnerID = Source.OwnerID;
			Target.OperationType = (ERenderManagerOperationType)Source.OperationType;


			switch ((ERenderManagerOperationType)Source.OperationType)
			{
			case ERenderManagerOperationType::Op_LineDraw:
			{
				// Color
				uint8* ColorPtr = ((uint8*)&Source.Color);
				Target.Color.R = ColorPtr[0];
				Target.Color.G = ColorPtr[1];
				Target.Color.B = ColorPtr[2];
				Target.Color.A = ColorPtr[3];

				// Thickness
				Target.Thickness = Source.Thickness;

				//P 1  1, 20
				//P 2  2, 20
				Target.P1.X = GetDecompressedFloat<10000, 16>(Source.P1[0]);
				Target.P1.Y = GetDecompressedFloat<10000, 16>(Source.P1[1]);

				Target.P2.X = GetDecompressedFloat<10000, 16>(Source.P2[0]);
				Target.P2.Y = GetDecompressedFloat<10000, 16>(Source.P2[1]);

			}break;

			case ERenderManagerOperationType::Op_TexDraw:
			{
				// Texture
				const FNetSerializer* ObjSerializer = FObjectPtrNetSerializerPtr;
				const FNetSerializerConfig* ObjSerializerConfig = FObjectPtrSerializerConfigPtr;

				//Target.Texture
				FNetDequantizeArgs MemberArgsObj = Args;
				MemberArgsObj.NetSerializerConfig = NetSerializerConfigParam(ObjSerializerConfig);
				MemberArgsObj.Source = NetSerializerValuePointer(&Source.Texture);
				MemberArgsObj.Target = NetSerializerValuePointer(&Target.Texture);
				ObjSerializer->Dequantize(Context, MemberArgsObj);

				// P1 1, 20
				Target.P1.X = GetDecompressedFloat<10000, 16>(Source.P1[0]);
				Target.P1.Y = GetDecompressedFloat<10000, 16>(Source.P1[1]);

			}break;
			
			case ERenderManagerOperationType::Op_TriDraw:
			{
				// Color
				uint8* ColorPtr = ((uint8*)&Source.Color);
				Target.Color.R = ColorPtr[0];
				Target.Color.G = ColorPtr[1];
				Target.Color.B = ColorPtr[2];
				Target.Color.A = ColorPtr[3];

				// Material
				const FNetSerializer* ObjSerializer = FObjectPtrNetSerializerPtr;
				const FNetSerializerConfig* ObjSerializerConfig = FObjectPtrSerializerConfigPtr;

				//Target.Material
				FNetDequantizeArgs MemberArgsObj = Args;
				MemberArgsObj.NetSerializerConfig = NetSerializerConfigParam(ObjSerializerConfig);
				MemberArgsObj.Source = NetSerializerValuePointer(&Source.Material);
				MemberArgsObj.Target = NetSerializerValuePointer(&Target.Material);
				ObjSerializer->Dequantize(Context, MemberArgsObj);

				// Tris
				Target.Tris.Reset(Source.Tris.Num());
				Target.Tris.AddUninitialized(Source.Tris.Num());

				const FQuantizedTriData* SourceTriData = Source.Tris.GetData();

				if (Target.Tris.Num() > 0)
				{
					for (int32 i = 0; i < Target.Tris.Num(); ++i)
					{
						Target.Tris[i].P1.X = GetDecompressedFloat<10000, 16>(SourceTriData[i].P1[0]);
						Target.Tris[i].P1.Y = GetDecompressedFloat<10000, 16>(SourceTriData[i].P1[1]);
						Target.Tris[i].P2.X = GetDecompressedFloat<10000, 16>(SourceTriData[i].P2[0]);
						Target.Tris[i].P2.Y = GetDecompressedFloat<10000, 16>(SourceTriData[i].P2[1]);
						Target.Tris[i].P3.X = GetDecompressedFloat<10000, 16>(SourceTriData[i].P3[0]);
						Target.Tris[i].P3.Y = GetDecompressedFloat<10000, 16>(SourceTriData[i].P3[1]);
					}
				}

			}break;
			}
		}

		// Serialize into bitstream
		static void Serialize(FNetSerializationContext& Context, const FNetSerializeArgs& Args)
		{
			const QuantizedType& Source = *reinterpret_cast<const QuantizedType*>(Args.Source);
			FNetBitStreamWriter* Writer = Context.GetBitStreamWriter();

			Writer->WriteBits(Source.OwnerID, 32);
			Writer->WriteBits(Source.OperationType, 8);

			switch ((ERenderManagerOperationType)Source.OperationType)
			{
			case ERenderManagerOperationType::Op_LineDraw:
			{
				// Color
				Writer->WriteBits(Source.Color, 32);

				// Thickness
				Writer->WriteBits(Source.Thickness, 32);

				//P 1  1, 20
				//P 2  2, 20
				if (Writer->WriteBool(Source.P1[0] != 0)) {Writer->WriteBits(Source.P1[0], 16);}
				if (Writer->WriteBool(Source.P1[1] != 0)) { Writer->WriteBits(Source.P1[1], 16);}
				if (Writer->WriteBool(Source.P2[0] != 0)) { Writer->WriteBits(Source.P2[0], 16);}
				if (Writer->WriteBool(Source.P2[1] != 0)) { Writer->WriteBits(Source.P2[1], 16);}

			}break;

			case ERenderManagerOperationType::Op_TexDraw:
			{
				// Texture
				const FNetSerializer* ObjSerializer = FObjectPtrNetSerializerPtr;
				const FNetSerializerConfig* ObjSerializerConfig = FObjectPtrSerializerConfigPtr;

				//Target.Texture
				FNetSerializeArgs MemberArgsObj = Args;
				MemberArgsObj.NetSerializerConfig = NetSerializerConfigParam(ObjSerializerConfig);
				MemberArgsObj.Source = NetSerializerValuePointer(&Source.Texture);
				ObjSerializer->Serialize(Context, MemberArgsObj);

				// P1 1, 20
				if (Writer->WriteBool(Source.P1[0] != 0)) { Writer->WriteBits(Source.P1[0], 16); }
				if (Writer->WriteBool(Source.P1[1] != 0)) { Writer->WriteBits(Source.P1[1], 16); }

			}break;

			case ERenderManagerOperationType::Op_TriDraw:
			{
				// Color
				Writer->WriteBits(Source.Color, 32);

				// Material
				const FNetSerializer* ObjSerializer = FObjectPtrNetSerializerPtr;
				const FNetSerializerConfig* ObjSerializerConfig = FObjectPtrSerializerConfigPtr;

				//Target.Material
				FNetSerializeArgs MemberArgsObj = Args;
				MemberArgsObj.NetSerializerConfig = NetSerializerConfigParam(ObjSerializerConfig);
				MemberArgsObj.Source = NetSerializerValuePointer(&Source.Material);
				ObjSerializer->Serialize(Context, MemberArgsObj);

				// Tris
				const FQuantizedTriData* TargetTriData = Source.Tris.GetData();

				uint32 TriSize = Source.Tris.Num();
				Writer->WriteBits(TriSize, 32);

				if (Source.Tris.Num() > 0)
				{
					for (uint32 i = 0; i < Source.Tris.Num(); ++i)
					{
						Writer->WriteBits(TargetTriData[i].P1[0], 16);
						Writer->WriteBits(TargetTriData[i].P1[1], 16);
						Writer->WriteBits(TargetTriData[i].P2[0], 16);
						Writer->WriteBits(TargetTriData[i].P2[1], 16);
						Writer->WriteBits(TargetTriData[i].P3[0], 16);
						Writer->WriteBits(TargetTriData[i].P3[1], 16);
					}
					//Writer->WriteBitStream((uint32*)TargetTriData, 0, (Source.Tris.Num() * sizeof(FQuantizedTriData)) * 8);
				}

			}break;
			}
		}

		// Deserialize from bitstream
		static void Deserialize(FNetSerializationContext& Context, const FNetDeserializeArgs& Args)
		{
			QuantizedType& Target = *reinterpret_cast<QuantizedType*>(Args.Target);
			FNetBitStreamReader* Reader = Context.GetBitStreamReader();

			Target.OwnerID = Reader->ReadBits(32);
			const uint8 NewOperationType = (uint8)Reader->ReadBits(8);
			ReleaseStaleDynamicState(Context, Target, NewOperationType);
			Target.OperationType = NewOperationType;


			switch ((ERenderManagerOperationType)Target.OperationType)
			{
			case ERenderManagerOperationType::Op_LineDraw:
			{
				// Color
				Target.Color = Reader->ReadBits(32);

				// Thickness
				Target.Thickness = Reader->ReadBits(32);

				//P 1  1, 20
				//P 2  2, 20
				Target.P1[0] = Reader->ReadBool() ? Reader->ReadBits(16) : 0;
				Target.P1[1] = Reader->ReadBool() ? Reader->ReadBits(16) : 0;
				Target.P2[0] = Reader->ReadBool() ? Reader->ReadBits(16) : 0;
				Target.P2[1] = Reader->ReadBool() ? Reader->ReadBits(16) : 0;

			}break;

			case ERenderManagerOperationType::Op_TexDraw:
			{
				// Texture
				const FNetSerializer* ObjSerializer = FObjectPtrNetSerializerPtr;
				const FNetSerializerConfig* ObjSerializerConfig = FObjectPtrSerializerConfigPtr;

				//Target.Texture
				FNetDeserializeArgs MemberArgsObj = Args;
				MemberArgsObj.NetSerializerConfig = NetSerializerConfigParam(ObjSerializerConfig);
				MemberArgsObj.Target = NetSerializerValuePointer(&Target.Texture);
				ObjSerializer->Deserialize(Context, MemberArgsObj);

				// P1 1, 20
				Target.P1[0] = Reader->ReadBool() ? Reader->ReadBits(16) : 0;
				Target.P1[1] = Reader->ReadBool() ? Reader->ReadBits(16) : 0;

			}break;

			case ERenderManagerOperationType::Op_TriDraw:
			{
				// Color
				Target.Color = Reader->ReadBits(32);

				// Material
				const FNetSerializer* ObjSerializer = FObjectPtrNetSerializerPtr;
				const FNetSerializerConfig* ObjSerializerConfig = FObjectPtrSerializerConfigPtr;

				//Target.Material
				FNetDeserializeArgs MemberArgsObj = Args;
				MemberArgsObj.NetSerializerConfig = NetSerializerConfigParam(ObjSerializerConfig);
				MemberArgsObj.Target = NetSerializerValuePointer(&Target.Material);
				ObjSerializer->Deserialize(Context, MemberArgsObj);

				// Tris
				uint32 TriSize = Reader->ReadBits(32);
				Target.Tris.AdjustSize(Context, TriSize);

				FQuantizedTriData* TargetTriData = Target.Tris.GetData();

				if (Target.Tris.Num() > 0)
				{
					for (uint32 i = 0; i < TriSize; ++i)
					{
						TargetTriData[i].P1[0] = Reader->ReadBits(16);
						TargetTriData[i].P1[1] = Reader->ReadBits(16);
						TargetTriData[i].P2[0] = Reader->ReadBits(16);
						TargetTriData[i].P2[1] = Reader->ReadBits(16);
						TargetTriData[i].P3[0] = Reader->ReadBits(16);
						TargetTriData[i].P3[1] = Reader->ReadBits(16);
					}
					//Reader->ReadBitStream((uint32*)&TargetTriData, (TriSize * sizeof(FQuantizedTriData)) * 8);
				}
			}break;
			}
		}

		// Compare two instances to see if they differ
		static bool IsEqual(FNetSerializationContext& Context, const FNetIsEqualArgs& Args)
		{
			// This struct is never stored, it is only packed and sent once to catch a client up
			return false;
		}

		static void CloneDynamicState(FNetSerializationContext& Context, const FNetCloneDynamicStateArgs& Args)
		{
			const QuantizedType* Source = reinterpret_cast<const QuantizedType*>(Args.Source);
			QuantizedType* Target = reinterpret_cast<QuantizedType*>(Args.Target);

			Target->OwnerID = Source->OwnerID;
			Target->OperationType = Source->OperationType;


			switch ((ERenderManagerOperationType)Target->OperationType)
			{
			case ERenderManagerOperationType::Op_LineDraw:
			{
				// Color
				Target->Color = Source->Color;

				// Thickness
				Target->Thickness = Source->Thickness;

				//P 1  1, 20
				//P 2  2, 20
				Target->P1[0] = Source->P1[0];
				Target->P1[1] = Source->P1[1];
				Target->P2[0] = Source->P2[0];
				Target->P2[1] = Source->P2[1];

			}break;

			case ERenderManagerOperationType::Op_TexDraw:
			{
				// Texture
				const FNetSerializer* ObjSerializer = FObjectPtrNetSerializerPtr;
				const FNetSerializerConfig* ObjSerializerConfig = FObjectPtrSerializerConfigPtr;

				FNetCloneDynamicStateArgs ObjMemberArgs = Args;
				ObjMemberArgs.NetSerializerConfig = NetSerializerConfigParam(ObjSerializerConfig);
				ObjMemberArgs.Target = NetSerializerValuePointer(&Target->Texture);
				ObjMemberArgs.Source = NetSerializerValuePointer(&Source->Texture);
				ObjSerializer->CloneDynamicState(Context, ObjMemberArgs);
				
				// P1 1, 20
				Target->P1[0] = Source->P1[0];
				Target->P1[1] = Source->P1[1];

			}break;

			case ERenderManagerOperationType::Op_TriDraw:
			{
				// Color
				Target->Color = Source->Color;

				// Material
				const FNetSerializer* ObjSerializer = FObjectPtrNetSerializerPtr;
				const FNetSerializerConfig* ObjSerializerConfig = FObjectPtrSerializerConfigPtr;

				FNetCloneDynamicStateArgs ObjMemberArgs = Args;
				ObjMemberArgs.NetSerializerConfig = NetSerializerConfigParam(ObjSerializerConfig);
				ObjMemberArgs.Target = NetSerializerValuePointer(&Target->Material);
				ObjMemberArgs.Source = NetSerializerValuePointer(&Source->Material);
				ObjSerializer->CloneDynamicState(Context, ObjMemberArgs);

			}break;
			}

			// Always clone the tris, the state was memcpy'd so any allocation would otherwise be shared and double freed
			Target->Tris.Clone(Context, Source->Tris);
		}

		static void FreeDynamicState(FNetSerializationContext& Context, const FNetFreeDynamicStateArgs& Args)
		{
			QuantizedType& Target = *reinterpret_cast<QuantizedType*>(Args.Source);
			Target.Tris.Free(Context);

			// The soft object references hold string allocations (asset paths) that need to be released as well
			switch ((ERenderManagerOperationType)Target.OperationType)
			{
			case ERenderManagerOperationType::Op_TexDraw:
			{
				FreeSoftObjectRef(Context, Target.Texture);
			}break;
			case ERenderManagerOperationType::Op_TriDraw:
			{
				FreeSoftObjectRef(Context, Target.Material);
			}break;
			default: break;
			}
		}

		static void CollectNetReferences(FNetSerializationContext& Context, const FNetCollectReferencesArgs& Args)
		{
			const QuantizedType& Source = *reinterpret_cast<const QuantizedType*>(Args.Source);

			const FQuantizedSoftObjectRef* SoftRef = nullptr;
			switch ((ERenderManagerOperationType)Source.OperationType)
			{
			case ERenderManagerOperationType::Op_TexDraw: SoftRef = &Source.Texture; break;
			case ERenderManagerOperationType::Op_TriDraw: SoftRef = &Source.Material; break;
			default: break;
			}

			if (!SoftRef)
			{
				return;
			}

			FNetCollectReferencesArgs CollectArgs = Args;
			CollectArgs.NetSerializerConfig = NetSerializerConfigParam(FObjectPtrSerializerConfigPtr);
			CollectArgs.Source = NetSerializerValuePointer(SoftRef);
			FObjectPtrNetSerializerPtr->CollectNetReferences(Context, CollectArgs);
		}

		static void FreeSoftObjectRef(FNetSerializationContext& Context, FQuantizedSoftObjectRef& Ref)
		{
			FNetFreeDynamicStateArgs FreeArgs = {};
			FreeArgs.NetSerializerConfig = NetSerializerConfigParam(FObjectPtrSerializerConfigPtr);
			FreeArgs.Source = NetSerializerValuePointer(&Ref);
			FObjectPtrNetSerializerPtr->FreeDynamicState(Context, FreeArgs);

			// Back to a valid zero state
			FMemory::Memzero(Ref);
		}

		// Frees dynamic state of the previous operation type before a different type is written into the same storage
		static void ReleaseStaleDynamicState(FNetSerializationContext& Context, QuantizedType& Target, uint8 NewOperationType)
		{
			const ERenderManagerOperationType OldType = (ERenderManagerOperationType)Target.OperationType;
			const ERenderManagerOperationType NewType = (ERenderManagerOperationType)NewOperationType;

			if (OldType == NewType)
			{
				return;
			}

			if (OldType == ERenderManagerOperationType::Op_TexDraw)
			{
				FreeSoftObjectRef(Context, Target.Texture);
			}
			else if (OldType == ERenderManagerOperationType::Op_TriDraw)
			{
				FreeSoftObjectRef(Context, Target.Material);
				Target.Tris.Free(Context);
			}
		}
	};


	static const FName PropertyNetSerializerRegistry_NAME_BPVRReplicatedTextureStore("BPVRReplicatedTextureStore");
	UE_NET_IMPLEMENT_NAMED_STRUCT_NETSERIALIZER_INFO(PropertyNetSerializerRegistry_NAME_BPVRReplicatedTextureStore, FBPVRReplicatedTextureStoreNetSerializer);

	FBPVRReplicatedTextureStoreNetSerializer::FNetSerializerRegistryDelegates::~FNetSerializerRegistryDelegates()
	{
		UE_NET_UNREGISTER_NETSERIALIZER_INFO(PropertyNetSerializerRegistry_NAME_BPVRReplicatedTextureStore);
	}

	void FBPVRReplicatedTextureStoreNetSerializer::FNetSerializerRegistryDelegates::OnPreFreezeNetSerializerRegistry()
	{
		UE_NET_REGISTER_NETSERIALIZER_INFO(PropertyNetSerializerRegistry_NAME_BPVRReplicatedTextureStore);
	}


	UE_NET_IMPLEMENT_SERIALIZER(FBPVRReplicatedTextureStoreNetSerializer);



	static const FName PropertyNetSerializerRegistry_NAME_RenderManagerOperation("RenderManagerOperation");
	UE_NET_IMPLEMENT_NAMED_STRUCT_NETSERIALIZER_INFO(PropertyNetSerializerRegistry_NAME_RenderManagerOperation, FRenderManagerOperationNetSerializer);

	FRenderManagerOperationNetSerializer::FNetSerializerRegistryDelegates::~FNetSerializerRegistryDelegates()
	{
		UE_NET_UNREGISTER_NETSERIALIZER_INFO(PropertyNetSerializerRegistry_NAME_RenderManagerOperation);
	}

	void FRenderManagerOperationNetSerializer::FNetSerializerRegistryDelegates::OnPreFreezeNetSerializerRegistry()
	{
		InitNetSerializer();

		UE_NET_REGISTER_NETSERIALIZER_INFO(PropertyNetSerializerRegistry_NAME_RenderManagerOperation);
	}


	UE_NET_IMPLEMENT_SERIALIZER(FRenderManagerOperationNetSerializer);
}
