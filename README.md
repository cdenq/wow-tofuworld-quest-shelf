# mod-tofu-quest-shelf

Tofu Worldview module for AzerothCore with mod-playerbots (3.3.5a): a quest shelf beside the 25-slot quest log.

The 3.3.5a quest log is 25 slots of player update fields that the client reads, so it cannot grow. The shelf holds quests outside the log instead:

- **Shelve:** the quest gives up its log slot and keeps its status, progress, and items. `acore_characters.tofu_quest_shelf` says which quests are shelved, with the progress they had then.
- **Still held:** its giver does not offer it again, and a completed one is turned in at its ender straight from the shelf.
- **Take back:** the quest goes into a free slot with its progress; item objectives are counted from your bags again, so a completed quest stays completed as long as you still have the items.
- **Drop:** the quest is abandoned, and its quest items go with it.
- **Login:** the core fills the 25 slots in database order, shelved quests included, so the module clears theirs and gives the slots to the quests that belong in the log.
- **Paused:** a shelved quest gets no credit while it is on the shelf.
- **Full log:** accepting a quest with a full log shelves one quest first: a completed quest before an incomplete one, then the one that has been in the log the longest. The 3.3.5a client refuses an accept by itself while its log is full and never sends it, so the TofuQuestShelf addon holds the click, sends `.shelf room`, and accepts once the slot is free. Core patch 0005 (`Tofu.Quests.LogFullHook = 1`, Tofu Worldview internal repo) does the same on the server for accepts that do reach it.
- **Turn-in:** after you turn in a quest, shelved quests come back into the free slots, longest shelved first.
- Never shelved: timed quests, quests whose giver put a spell on you for them, failed quests, quests that fail when you die, and escort and scripted-event quests (`SpecialFlags` bit 2 with no `areatrigger_involvedrelation` row).

## Commands (players)

| Command | Does |
|---|---|
| `.shelf` or `.shelf list` | Lists the shelf and the two switches |
| `.shelf add <quest link or id>` | Shelves a quest from your log |
| `.shelf take <quest link or id>` | Takes a quest back (needs a free slot) |
| `.shelf swap <shelved quest> <quest in your log>` | Shelves the second and takes back the first |
| `.shelf drop <quest link or id>` | Removes a quest from the shelf for good (abandoned, its quest items too) |
| `.shelf auto on\|off` | Bring shelved quests back after a turn-in (per character) |
| `.shelf overflow on\|off` | Shelve a quest when the log is full (per character) |
| `.shelf room` | Shelve one quest by the full-log rule when the log is full (the addon sends it before an accept); answers the addon `R^1` or `R^0` |

## Client addon

`addon/TofuQuestShelf` docks a Quest Shelf panel (a "Shelf (n)" tab, Shelve selected quest, the two switches, and each shelved quest with Take, Swap, and Drop) to the right of the open quest log: Carbonite's quest window when Carbonite is loaded, else the stock quest log. With Carbonite, its quest list's right-click menu also gets "Shelve (Quest Shelf)". `/shelf` opens it. The server whispers the shelf to the addon as hidden addon messages (prefix `TofuShelf`); the addon sends `.shelf` commands on the core's addon command channel.

## Bots

A character that runs as a bot has its own shelf, the one you see when you log in on it: while it is a bot there is no addon and no `.shelf` commands, and it changes only through `src/TofuQuestShelf.h` (other modules) and by turning in a quest on it. mod-tofubots-adjustments registers a listener (`TofuQuestShelf::SetListener`) and makes your multibox alts shelve, take back, and drop their copies when you do, its `qsync` shelves a bot's quest when the log is full, and its `qhard` empties a bot's log and shelf. Without that listener (or while it declines), shelving fires the core's quest abandon hook, so mod-autonomous-altbots multibox drops the quest from your alts, and taking it back is a quest accept, so multibox gives it to them again (`AutonomousAltBots.Multibox.AcceptFallback = 1`). `TofuQuestShelf.MirrorToBots = 0` turns both off.

## Install

- Conf: `conf/mod_tofu_quest_shelf.conf.dist` (`TofuQuestShelf.Enable = 1` to turn it on).
- SQL: `data/sql/db-characters/tofu_quest_shelf_01_tables.sql` (applied by the updater). Revert: `revert/revert_tofu_quest_shelf_01_tables.sql`, outside `data/sql`, after the module is out of the build.
- Requires core patch 0005 for shelving on a full log; it compiles only against a core with that patch (it overrides `OnPlayerQuestLogFull`).
