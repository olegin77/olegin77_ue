// A minimal, server-authoritative player pawn for the WairldServer-bound build. It has NO movement
// component — its position is driven entirely by UWairldNetClient (predict/reconcile against the
// headless WairldServer). This deliberately bypasses the project's MMOKit player Blueprints (which are
// mid-migration / broken) so the new-server player path is clean C++ with no Blueprint dependency.
#pragma once

#include "CoreMinimal.h"
#include "GameFramework/Pawn.h"
#include "WairldPlayerPawn.generated.h"

UCLASS()
class WAIRLDNET_API AWairldPlayerPawn : public APawn
{
	GENERATED_BODY()
public:
	AWairldPlayerPawn();

	UPROPERTY(VisibleAnywhere, Category = "Wairld") TObjectPtr<class UCapsuleComponent>      Capsule  = nullptr;
	UPROPERTY(VisibleAnywhere, Category = "Wairld") TObjectPtr<class UStaticMeshComponent>   Body     = nullptr;
	UPROPERTY(VisibleAnywhere, Category = "Wairld") TObjectPtr<class USpringArmComponent>    SpringArm = nullptr;
	UPROPERTY(VisibleAnywhere, Category = "Wairld") TObjectPtr<class UCameraComponent>       Camera   = nullptr;
};
