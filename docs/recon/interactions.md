# Interactions and inventory (recon, 2026-10-28)

From udump (focus: InteractObject, InteractionManager, BaseDoor, Inventory, DoorOpener) — for Stage 5c (touch to interact) and 5d (floating inventory).

## Interactions
- `PlayerController.IManager` → `EInteractionManager` (Object): `Interactions` (array of EInteractObject in reach), **`SelectedInteractions`** (int index of the one Interact uses), script functions `SelectNextItem`, `SelectPreviousItem`, `GetNbInteractions`, `Interact`, `CPPGetCurrentInteraction`.
- `EInteractObject` (Actor): `iPriority`, `InteractionID`, `bLock`, `bExclusive`, `bDisplayOnly`, `InteractionPlayerController`; functions `Interact`, `InitInteract`, `PostInteract`, `GetDescription`, `SetInteractLocation`.
- Subclasses include EDoorInteraction, EKeyPadInteraction (EPopObjectInteraction), EPickupInteraction, EPickLockInteraction, EHackingInteraction, EAlarmInteraction, EComputerInteraction, ESwitch..., EObjectiveInteraction, EHandCuffsInteraction, EMedKitInteraction, ... (≈60).
- Doors: `EBaseDoor` (EGameplayObject): eStatus/eLocked/DoorType, FrontOpener/BackOpener (EDoorOpener: EKeyPad, ...), GetInteraction, DoOpen/DoClose; `ESwingingDoor`, `EFireDoor`.
- Plan (5c): each tick in gameplay, for each hand: nearest interaction object in `Interactions` within ~25 cm of the hand → set `SelectedInteractions` to it and press Interaction on a grip/trigger "touch" — the game's own animation and outcome, the hand only chooses which.

## Inventory
- `EPawn.FullInventory` → `EInventory`: `InventoryList` (array), `BackPackPrimSelectedItem`, `BackPackSecSelectedItem`, `PreviousEquipedItem`; script functions `SetSelectedItem`, `GetSelectedItem`, `GetItemByClass`, `UnEquipItem`.
- `EInventoryItem` (EGameplayObject): `ItemName` (string), `Category` (byte, enum eInvCategory), `Quantity`, `PackQuantity`, `bEquipable`; states s_Inventory / s_Selected; functions `Select`, `UnSelect`, `UseItem`.
- `EPawn.HandItem`: what Sam holds now.
- Plan (5d): read InventoryList (names, categories, quantities) for the floating wheel; select via the game's own path (SetSelectedItem or the QuickInventory flow), to be tested.
