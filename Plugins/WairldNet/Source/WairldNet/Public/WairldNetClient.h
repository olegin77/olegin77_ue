// WairldNet client subsystem — connects to the headless WairldServer over UDP, decodes the
// AOI-filtered binary delta snapshots, and visualizes server-driven entities (debug spheres).
// Active in PIE/game. Start the server (WairldServer.exe server) then Play.
#pragma once

#include "CoreMinimal.h"
#include "Subsystems/GameInstanceSubsystem.h"
#include "Tickable.h"
#include "WairldNetClient.generated.h"

class FSocket;
class ISocketSubsystem;

USTRUCT()
struct FWairldEntityProxy
{
	GENERATED_BODY()
	FVector TargetPos = FVector::ZeroVector; // server-authoritative (dequantized)
	FVector RenderPos = FVector::ZeroVector; // smoothed toward target (interp)
	float   Yaw = 0.f;
	uint32  LastQx = 0xFFFFFFFFu, LastQy = 0xFFFFFFFFu, LastQz = 0xFFFFFFFFu;
	uint16  LastQyaw = 0xFFFF;
	bool    Seen = false;
	double  LastUpdate = 0.0;
};

UCLASS()
class WAIRLDNET_API UWairldNetClient : public UGameInstanceSubsystem, public FTickableGameObject
{
	GENERATED_BODY()
public:
	virtual void Initialize(FSubsystemCollectionBase& Collection) override;
	virtual void Deinitialize() override;

	// FTickableGameObject
	virtual void Tick(float DeltaTime) override;
	virtual bool IsTickable() const override { return bConnected; }
	virtual TStatId GetStatId() const override { RETURN_QUICK_DECLARE_CYCLE_STAT(UWairldNetClient, STATGROUP_Tickables); }
	virtual bool IsTickableInEditor() const override { return false; }

	// Config (defaults match WairldServer)
	UPROPERTY(EditAnywhere, Category = "WairldNet") FString ServerHost = TEXT("127.0.0.1");
	UPROPERTY(EditAnywhere, Category = "WairldNet") int32   ServerPort = 7777;
	// LOD: nearest N entities get individual "character" actors; the rest are instanced cubes.
	UPROPERTY(EditAnywhere, Category = "WairldNet") int32   NearPoolSize = 40;
	UPROPERTY(EditAnywhere, Category = "WairldNet") bool    bAnchorOnPlayer = true;

	// Owned-player server-authoritative control (predict + reconcile against WairldServer serverpred).
	// When true, the local player's position is driven by the server: client samples input, predicts
	// locally for responsiveness, sends MSG_INPUT, and reconciles to MSG_PLAYER_STATE. Port 7778.
	UPROPERTY(EditAnywhere, Category = "WairldNet|Player") bool  bDriveLocalPlayer = true;
	UPROPERTY(EditAnywhere, Category = "WairldNet|Player") int32 PredPort = 7778;
	UPROPERTY(EditAnywhere, Category = "WairldNet|Player") float PlayerSpeed = 500.f; // cm/s, MUST match server PLAYER_SPEED

private:
	void SendHello();
	void Receive();
	void DecodeSnapshot(const uint8* Data, int32 Len);
	void DrawProxies();
	void EnsureCrowdRenderer(class UWorld* World);
	void EnsureNearPool(class UWorld* World);

	// --- owned-player predict/reconcile ---
	void SendPredHello();
	void TickPlayer(float DeltaTime);
	void ReceivePred();
	void OnPlayerState(uint32 LastSeq, float AuthX, float AuthY);
	class APawn* GetLocalPawn() const;

	UPROPERTY() TObjectPtr<class AActor> CrowdHolder = nullptr;
	UPROPERTY() TObjectPtr<class UInstancedStaticMeshComponent> CrowdISM = nullptr;
	UPROPERTY() TArray<TObjectPtr<class AActor>> NearPool;
	bool bNearPoolReady = false;

	FSocket* Socket = nullptr;
	ISocketSubsystem* SocketSub = nullptr;
	TSharedPtr<class FInternetAddr> ServerAddr;
	double LastHello = 0.0;
	bool bConnected = false;

	TMap<uint32, FWairldEntityProxy> Proxies;
	int32 LastEntityCount = 0;

	// --- owned-player predict/reconcile state (server coords are cm, world centred at 0) ---
	FSocket* PredSocket = nullptr;
	TSharedPtr<class FInternetAddr> PredServerAddr;
	double LastPredHello = 0.0;

	struct FBufferedInput { uint32 Seq; float Mx; float My; float Dt; };
	TArray<FBufferedInput> PendingInputs; // unacked inputs, ascending seq, replayed on reconcile
	uint32  InputSeq      = 0;
	float   AuthX = 0.f, AuthY = 0.f;     // last authoritative server position
	uint32  LastAckedSeq  = 0;
	float   PredX = 0.f, PredY = 0.f;     // predicted (displayed) position = Auth + replayed unacked inputs
	bool    bAnchorSet    = false;
	FVector PawnAnchor    = FVector::ZeroVector; // UE world pos that maps to server (0,0)
	bool    bMovementDisabled = false;
	float   LastSentYaw   = 0.f;
};
