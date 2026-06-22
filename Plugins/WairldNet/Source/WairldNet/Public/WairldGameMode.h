// Clean GameMode for the WairldServer-bound rebuild: spawns AWairldPlayerPawn (server-driven) and
// uses the stock PlayerController. No MMOKit / login / WebSocket dependency — the build boots straight
// into the world and the player is authoritative on the headless WairldServer (via UWairldNetClient).
#pragma once

#include "CoreMinimal.h"
#include "GameFramework/GameModeBase.h"
#include "WairldGameMode.generated.h"

UCLASS()
class WAIRLDNET_API AWairldGameMode : public AGameModeBase
{
	GENERATED_BODY()
public:
	AWairldGameMode();
};
