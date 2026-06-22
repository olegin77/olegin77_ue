#include "WairldGameMode.h"
#include "WairldPlayerPawn.h"
#include "GameFramework/PlayerController.h"

AWairldGameMode::AWairldGameMode()
{
	DefaultPawnClass      = AWairldPlayerPawn::StaticClass();
	PlayerControllerClass = APlayerController::StaticClass();
}
