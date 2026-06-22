#include "WairldNetClient.h"
#include "Sockets.h"
#include "SocketSubsystem.h"
#include "Common/UdpSocketBuilder.h"
#include "Interfaces/IPv4/IPv4Address.h"
#include "DrawDebugHelpers.h"
#include "Engine/World.h"
#include "Engine/Engine.h"
#include "GameFramework/PlayerController.h"
#include "GameFramework/Pawn.h"
#include "GameFramework/Character.h"
#include "GameFramework/CharacterMovementComponent.h"
#include "InputCoreTypes.h"
#include "Components/InstancedStaticMeshComponent.h"
#include "Components/StaticMeshComponent.h"
#include "Components/SceneComponent.h"
#include "Engine/StaticMesh.h"
#include "Materials/MaterialInterface.h"
#include "GameFramework/Actor.h"
#include <algorithm>

// --- Protocol constants (must match WairldServer/src/Protocol.h) ---
static constexpr int   WNET_POS_BITS  = 21;
static constexpr int   WNET_YAW_BITS  = 12;
static constexpr float WNET_WORLD_MIN = -1048576.f; // (UE defines WORLD_MIN/WORLD_MAX macros — do not reuse)
static constexpr float WNET_WORLD_MAX =  1048576.f;

static float DequantPos(uint32 q)
{
	const float t = static_cast<float>(q) / static_cast<float>((1u << WNET_POS_BITS) - 1u);
	return WNET_WORLD_MIN + t * (WNET_WORLD_MAX - WNET_WORLD_MIN);
}
static float DequantYaw(uint16 q)
{
	return (static_cast<float>(q) / static_cast<float>((1u << WNET_YAW_BITS) - 1u)) * (2.f * PI);
}

// BitReader mirroring the server BitWriter (LSB-first within each byte).
struct FWairldBitReader
{
	const uint8* B; int32 Len; int Cur = 0; int32 Idx = -1;
	uint32 ReadBits(int Bits)
	{
		uint32 v = 0;
		for (int i = 0; i < Bits; ++i)
		{
			if (Cur == 0) { ++Idx; Cur = 8; }
			const int pos = 8 - Cur;
			const int bit = (Idx < Len) ? ((B[Idx] >> pos) & 1) : 0;
			v |= (static_cast<uint32>(bit) << i);
			--Cur;
		}
		return v;
	}
};

// --- owned-player predict/reconcile protocol (must match WairldServer/src/main.cpp RunServerPred) ---
static constexpr uint8 WNET_MSG_INPUT        = 0x10;
static constexpr uint8 WNET_MSG_PLAYER_STATE = 0x11;

// Shared physics kernel — byte-identical to the server's ApplyMove so prediction matches authority.
static void WNetApplyMove(float& px, float& py, float mx, float my, float dt, float speed)
{
	px += mx * speed * dt;
	py += my * speed * dt;
	if (px < WNET_WORLD_MIN) px = WNET_WORLD_MIN;
	if (px > WNET_WORLD_MAX) px = WNET_WORLD_MAX;
	if (py < WNET_WORLD_MIN) py = WNET_WORLD_MIN;
	if (py > WNET_WORLD_MAX) py = WNET_WORLD_MAX;
}

void UWairldNetClient::Initialize(FSubsystemCollectionBase& Collection)
{
	Super::Initialize(Collection);

	SocketSub = ISocketSubsystem::Get(PLATFORM_SOCKETSUBSYSTEM);
	if (!SocketSub) return;

	Socket = FUdpSocketBuilder(TEXT("WairldNetClient"))
		.AsNonBlocking()
		.AsReusable()
		.WithReceiveBufferSize(256 * 1024)
		.Build();
	if (!Socket) return;

	ServerAddr = SocketSub->CreateInternetAddr();
	FIPv4Address Ip;
	FIPv4Address::Parse(ServerHost, Ip);
	ServerAddr->SetIp(Ip.Value);
	ServerAddr->SetPort(ServerPort);

	bConnected = true;
	SendHello();
	UE_LOG(LogTemp, Display, TEXT("WairldNet: client up, server %s:%d"), *ServerHost, ServerPort);

	// --- owned-player control socket (serverpred, port 7778) ---
	if (bDriveLocalPlayer)
	{
		PredSocket = FUdpSocketBuilder(TEXT("WairldNetPlayer"))
			.AsNonBlocking()
			.AsReusable()
			.WithReceiveBufferSize(64 * 1024)
			.Build();
		if (PredSocket)
		{
			PredServerAddr = SocketSub->CreateInternetAddr();
			FIPv4Address PIp;
			FIPv4Address::Parse(ServerHost, PIp);
			PredServerAddr->SetIp(PIp.Value);
			PredServerAddr->SetPort(PredPort);
			SendPredHello();
			UE_LOG(LogTemp, Display, TEXT("WairldNet: player-control up, serverpred %s:%d"), *ServerHost, PredPort);
		}
	}
}

void UWairldNetClient::Deinitialize()
{
	if (Socket && SocketSub) { Socket->Close(); SocketSub->DestroySocket(Socket); Socket = nullptr; }
	if (PredSocket && SocketSub) { PredSocket->Close(); SocketSub->DestroySocket(PredSocket); PredSocket = nullptr; }
	bConnected = false;
	Super::Deinitialize();
}

void UWairldNetClient::SendHello()
{
	if (!Socket || !ServerAddr.IsValid()) return;
	const uint8 Hello[4] = { 'H','I', 0, 0 };
	int32 Sent = 0;
	Socket->SendTo(Hello, 4, Sent, *ServerAddr);
	LastHello = FPlatformTime::Seconds();
}

void UWairldNetClient::Tick(float DeltaTime)
{
	if (!bConnected) return;
	if (FPlatformTime::Seconds() - LastHello > 1.0) SendHello();
	Receive();
	DrawProxies();

	if (bDriveLocalPlayer && PredSocket)
	{
		if (FPlatformTime::Seconds() - LastPredHello > 1.0) SendPredHello();
		ReceivePred();
		TickPlayer(DeltaTime);
	}
}

void UWairldNetClient::SendPredHello()
{
	if (!PredSocket || !PredServerAddr.IsValid()) return;
	const uint8 Hello[2] = { 'H', 'I' };
	int32 Sent = 0;
	PredSocket->SendTo(Hello, 2, Sent, *PredServerAddr);
	LastPredHello = FPlatformTime::Seconds();
}

void UWairldNetClient::ReceivePred()
{
	if (!PredSocket) return;
	uint8 Buf[64];
	int32 Read = 0;
	TSharedRef<FInternetAddr> From = SocketSub->CreateInternetAddr();
	while (PredSocket->RecvFrom(Buf, sizeof(Buf), Read, *From) && Read > 0)
	{
		if (Read >= 17 && Buf[0] == WNET_MSG_PLAYER_STATE)
		{
			uint32 LastSeq = 0, Qx = 0, Qy = 0, Qz = 0;
			int Off = 1;
			FMemory::Memcpy(&LastSeq, Buf + Off, 4); Off += 4;
			FMemory::Memcpy(&Qx,      Buf + Off, 4); Off += 4;
			FMemory::Memcpy(&Qy,      Buf + Off, 4); Off += 4;
			FMemory::Memcpy(&Qz,      Buf + Off, 4); Off += 4;
			OnPlayerState(LastSeq, DequantPos(Qx), DequantPos(Qy));
		}
	}
}

// Reconcile: snap to the authoritative position for LastSeq, then replay every input the server
// has not yet acked (Seq > LastSeq) to recompute the predicted position the player sees.
void UWairldNetClient::OnPlayerState(uint32 LastSeq, float InAuthX, float InAuthY)
{
	AuthX = InAuthX; AuthY = InAuthY;
	LastAckedSeq = LastSeq;
	PendingInputs.RemoveAll([LastSeq](const FBufferedInput& In) { return In.Seq <= LastSeq; });
	PredX = AuthX; PredY = AuthY;
	for (const FBufferedInput& In : PendingInputs)
		WNetApplyMove(PredX, PredY, In.Mx, In.My, In.Dt, PlayerSpeed);
}

APawn* UWairldNetClient::GetLocalPawn() const
{
	if (UGameInstance* GI = GetGameInstance())
		if (UWorld* W = GI->GetWorld())
			if (APlayerController* PC = W->GetFirstPlayerController())
				return PC->GetPawn();
	return nullptr;
}

// Sample local input -> predict immediately -> send MSG_INPUT -> drive the pawn to the (predicted/
// reconciled) server position. The server is authoritative; the client just predicts for responsiveness.
void UWairldNetClient::TickPlayer(float DeltaTime)
{
	APawn* Pawn = GetLocalPawn();
	if (!Pawn) return;
	APlayerController* PC = Cast<APlayerController>(Pawn->GetController());
	if (!PC) return;

	// Anchor: UE world position that corresponds to server (0,0). Captured once, at spawn.
	if (!bAnchorSet)
	{
		PawnAnchor = Pawn->GetActorLocation();
		bAnchorSet = true;
		PredX = AuthX = 0.f; PredY = AuthY = 0.f;
	}

	// Stop the CharacterMovementComponent from moving the pawn itself — the server position is authority.
	if (!bMovementDisabled)
	{
		if (ACharacter* Ch = Cast<ACharacter>(Pawn))
			if (UCharacterMovementComponent* CMC = Ch->GetCharacterMovement())
			{
				CMC->SetMovementMode(MOVE_Flying);   // kill gravity; we place the pawn explicitly
				CMC->StopMovementImmediately();
			}
		bMovementDisabled = true;
	}

	// --- raw input (input-system agnostic: WASD + arrows + left stick), rotated by view yaw ---
	float Fwd = 0.f, Rgt = 0.f;
	if (PC->IsInputKeyDown(EKeys::W) || PC->IsInputKeyDown(EKeys::Up))    Fwd += 1.f;
	if (PC->IsInputKeyDown(EKeys::S) || PC->IsInputKeyDown(EKeys::Down))  Fwd -= 1.f;
	if (PC->IsInputKeyDown(EKeys::D) || PC->IsInputKeyDown(EKeys::Right)) Rgt += 1.f;
	if (PC->IsInputKeyDown(EKeys::A) || PC->IsInputKeyDown(EKeys::Left))  Rgt -= 1.f;
	Fwd += PC->GetInputAnalogKeyState(EKeys::Gamepad_LeftY);
	Rgt += PC->GetInputAnalogKeyState(EKeys::Gamepad_LeftX);

	const float Yaw = PC->GetControlRotation().Yaw;
	const FRotationMatrix RotM(FRotator(0.f, Yaw, 0.f));
	FVector Move = RotM.GetUnitAxis(EAxis::X) * Fwd + RotM.GetUnitAxis(EAxis::Y) * Rgt;
	Move.Z = 0.f;
	if (Move.SizeSquared() > 1.f) Move.Normalize();
	const float Mx = Move.X, My = Move.Y;

	// Predict immediately (responsive) and buffer for reconciliation.
	const float Dt = FMath::Clamp(DeltaTime, 0.f, 0.1f);
	const uint32 Seq = ++InputSeq;
	WNetApplyMove(PredX, PredY, Mx, My, Dt, PlayerSpeed);
	PendingInputs.Add({ Seq, Mx, My, Dt });
	if (PendingInputs.Num() > 256) PendingInputs.RemoveAt(0, PendingInputs.Num() - 256, EAllowShrinking::No);

	// Send MSG_INPUT: [type:1][seq:4][mx:4][my:4][dt:4] = 17 bytes (matches server decode).
	if (PredSocket && PredServerAddr.IsValid())
	{
		uint8 Out[17];
		int O = 0;
		Out[O++] = WNET_MSG_INPUT;
		FMemory::Memcpy(Out + O, &Seq, 4); O += 4;
		FMemory::Memcpy(Out + O, &Mx,  4); O += 4;
		FMemory::Memcpy(Out + O, &My,  4); O += 4;
		FMemory::Memcpy(Out + O, &Dt,  4); O += 4;
		int32 Sent = 0;
		PredSocket->SendTo(Out, O, Sent, *PredServerAddr);
	}

	// Drive the pawn to the server-authoritative (predicted) position. Server is 2D; keep spawn Z.
	const FVector NewLoc(PawnAnchor.X + PredX, PawnAnchor.Y + PredY, PawnAnchor.Z);
	if (Move.SizeSquared() > KINDA_SMALL_NUMBER) LastSentYaw = FMath::RadiansToDegrees(FMath::Atan2(My, Mx));
	Pawn->SetActorLocationAndRotation(NewLoc, FRotator(0.f, LastSentYaw, 0.f), false, nullptr, ETeleportType::TeleportPhysics);

	if (GEngine)
		GEngine->AddOnScreenDebugMessage(7703, 0.2f, FColor::Cyan,
			FString::Printf(TEXT("Player: SERVER-AUTHORITATIVE  serverPos=(%.0f,%.0f)  ack=%u  pending=%d"),
				PredX, PredY, LastAckedSeq, PendingInputs.Num()));
}

void UWairldNetClient::Receive()
{
	if (!Socket) return;
	uint8 Buf[2048];
	int32 Read = 0;
	TSharedRef<FInternetAddr> From = SocketSub->CreateInternetAddr();
	while (Socket->RecvFrom(Buf, sizeof(Buf), Read, *From) && Read > 0)
	{
		DecodeSnapshot(Buf, Read);
	}
}

void UWairldNetClient::DecodeSnapshot(const uint8* Data, int32 Len)
{
	FWairldBitReader R{ Data, Len };
	const uint32 Count = R.ReadBits(16);
	LastEntityCount = static_cast<int32>(Count);
	const double Now = FPlatformTime::Seconds();
	for (uint32 i = 0; i < Count; ++i)
	{
		const uint32 NetId = R.ReadBits(20);
		const uint32 Mask  = R.ReadBits(4);
		FWairldEntityProxy& P = Proxies.FindOrAdd(NetId);
		if (Mask & 1) P.LastQx   = R.ReadBits(WNET_POS_BITS);
		if (Mask & 2) P.LastQy   = R.ReadBits(WNET_POS_BITS);
		if (Mask & 4) P.LastQz   = R.ReadBits(WNET_POS_BITS);
		if (Mask & 8) P.LastQyaw = static_cast<uint16>(R.ReadBits(WNET_YAW_BITS));
		P.TargetPos = FVector(DequantPos(P.LastQx), DequantPos(P.LastQy), DequantPos(P.LastQz));
		P.Yaw = DequantYaw(P.LastQyaw);
		if (!P.Seen) { P.RenderPos = P.TargetPos; P.Seen = true; }
		P.LastUpdate = Now;
	}
}

void UWairldNetClient::EnsureCrowdRenderer(UWorld* World)
{
	if (CrowdISM || !World) return;
	CrowdHolder = World->SpawnActor<AActor>();
	if (!CrowdHolder) return;
	USceneComponent* Root = NewObject<USceneComponent>(CrowdHolder, TEXT("Root"));
	CrowdHolder->SetRootComponent(Root);
	Root->RegisterComponent();
	CrowdISM = NewObject<UInstancedStaticMeshComponent>(CrowdHolder, TEXT("CrowdISM"));
	CrowdISM->SetupAttachment(Root);
	if (UStaticMesh* Mesh = LoadObject<UStaticMesh>(nullptr, TEXT("/Engine/BasicShapes/Cube.Cube")))
		CrowdISM->SetStaticMesh(Mesh);
	if (UMaterialInterface* Mat = LoadObject<UMaterialInterface>(nullptr, TEXT("/Engine/BasicShapes/BasicShapeMaterial.BasicShapeMaterial")))
		CrowdISM->SetMaterial(0, Mat);
	CrowdISM->SetCollisionEnabled(ECollisionEnabled::NoCollision);
	CrowdISM->SetCastShadow(false);
	CrowdISM->NumCustomDataFloats = 0;
	CrowdISM->RegisterComponent();
}

void UWairldNetClient::EnsureNearPool(UWorld* World)
{
	if (bNearPoolReady || !World) return;
	bNearPoolReady = true;
	// NEAR-tier "characters": engine has no guaranteed skeletal mesh, so use a character-proportioned
	// cylinder (always loads) — distinct from the FAR-tier cubes. Swap to a skeletal mesh later.
	UStaticMesh* Mesh = LoadObject<UStaticMesh>(nullptr, TEXT("/Engine/BasicShapes/Cylinder.Cylinder"));
	UMaterialInterface* Mat = LoadObject<UMaterialInterface>(nullptr, TEXT("/Engine/BasicShapes/BasicShapeMaterial.BasicShapeMaterial"));
	const int32 Count = FMath::Max(0, NearPoolSize);
	NearPool.Reserve(Count);
	for (int32 i = 0; i < Count; ++i)
	{
		AActor* A = World->SpawnActor<AActor>();
		if (!A) continue;
		USceneComponent* Root = NewObject<USceneComponent>(A, *FString::Printf(TEXT("NearRoot%d"), i));
		A->SetRootComponent(Root); Root->RegisterComponent();
		UStaticMeshComponent* SMC = NewObject<UStaticMeshComponent>(A, *FString::Printf(TEXT("NearSMC%d"), i));
		SMC->SetupAttachment(Root);
		if (Mesh) SMC->SetStaticMesh(Mesh);
		if (Mat) SMC->SetMaterial(0, Mat);
		SMC->SetCollisionEnabled(ECollisionEnabled::NoCollision);
		SMC->SetCastShadow(false);
		SMC->RegisterComponent();
		A->SetActorHiddenInGame(true);
		NearPool.Add(A);
	}
}

void UWairldNetClient::DrawProxies()
{
	UWorld* World = GetGameInstance() ? GetGameInstance()->GetWorld() : nullptr;
	if (!World) return;
	EnsureCrowdRenderer(World);
	EnsureNearPool(World);
	const double Now = FPlatformTime::Seconds();

	if (GEngine)
	{
		GEngine->AddOnScreenDebugMessage(7701, 0.2f, FColor::Green,
			FString::Printf(TEXT("WairldNet: %d entities from custom server (AOI snapshot over UDP)"), LastEntityCount));
	}

	// interpolate + cull + centroid
	FVector Centroid = FVector::ZeroVector; int32 Live = 0;
	for (auto It = Proxies.CreateIterator(); It; ++It)
	{
		FWairldEntityProxy& P = It.Value();
		if (Now - P.LastUpdate > 1.0) { It.RemoveCurrent(); continue; }
		P.RenderPos = FMath::VInterpTo(P.RenderPos, P.TargetPos, World->GetDeltaSeconds(), 10.f);
		Centroid += P.RenderPos; ++Live;
	}
	if (!CrowdISM) return;
	if (Live == 0)
	{
		CrowdISM->ClearInstances();
		for (AActor* A : NearPool) if (A) A->SetActorHiddenInGame(true);
		return;
	}
	Centroid /= Live;

	// Anchor the server's AOI window: on the local player (crowd surrounds you) or world origin.
	FVector Anchor(0.f, 0.f, 0.f);
	if (bAnchorOnPlayer)
		if (APlayerController* PC = World->GetFirstPlayerController())
			if (APawn* Pawn = PC->GetPawn()) Anchor = Pawn->GetActorLocation();
	const FVector PlayerPos = Anchor;

	// Compute draw positions and sort by distance to the player for LOD tier assignment.
	struct FDraw { FVector Pos; float Yaw; float DistSq; };
	TArray<FDraw> Draws; Draws.Reserve(Live);
	for (auto& Pair : Proxies)
	{
		const FVector DrawPos = Anchor + (Pair.Value.RenderPos - Centroid);
		Draws.Add({ DrawPos, Pair.Value.Yaw, static_cast<float>(FVector::DistSquared(DrawPos, PlayerPos)) });
	}
	Draws.Sort([](const FDraw& A, const FDraw& B) { return A.DistSq < B.DistSq; });

	const int32 NearCount = FMath::Min(Live, NearPool.Num());

	// NEAR tier — individual "character" actors (cylinders) for the closest entities.
	for (int32 i = 0; i < NearCount; ++i)
	{
		AActor* A = NearPool[i];
		if (!A) continue;
		A->SetActorLocationAndRotation(Draws[i].Pos + FVector(0, 0, 100.f),
			FRotator(0.f, FMath::RadiansToDegrees(Draws[i].Yaw), 0.f), false, nullptr, ETeleportType::TeleportPhysics);
		A->SetActorHiddenInGame(false);
	}
	for (int32 i = NearCount; i < NearPool.Num(); ++i)
		if (NearPool[i]) NearPool[i]->SetActorHiddenInGame(true);

	// FAR tier — instanced cubes (one draw call) for everyone else.
	TArray<FTransform> Xforms; Xforms.Reserve(Live - NearCount);
	for (int32 i = NearCount; i < Live; ++i)
	{
		Xforms.Add(FTransform(FRotator(0.f, FMath::RadiansToDegrees(Draws[i].Yaw), 0.f),
			Draws[i].Pos, FVector(1.2f, 1.2f, 2.2f)));
		DrawDebugBox(World, Draws[i].Pos + FVector(0, 0, 110.f), FVector(50.f, 50.f, 110.f),
			FColor::Cyan, false, 0.f, 0, 4.f);
	}
	CrowdISM->ClearInstances();
	if (Xforms.Num() > 0) CrowdISM->AddInstances(Xforms, /*bShouldReturnIndices*/ false, /*bWorldSpace*/ true);

	if (GEngine)
	{
		GEngine->AddOnScreenDebugMessage(7702, 0.2f, FColor::Yellow,
			FString::Printf(TEXT("LOD: NEAR=%d (character actors) FAR=%d (instanced) | %d server entities"),
				NearCount, Live - NearCount, Live));
	}
}
