/*
 * mod-tofu-quest-shelf (Tofu Worldview): the shelf's interface for other modules (mod-tofubots-adjustments).
 *
 * Every character can hold a shelf. Real players see theirs through the TofuQuestShelf addon and the .shelf commands; while
 * a character runs as a bot its shelf is changed only through these calls (and a turn-in of a quest on it). A shelved quest keeps
 * its status (Player::GetQuestStatus) and its items and has no log slot (Player::FindQuestSlot). Call these on the world thread, or on the character's
 * own map thread.
 */

#ifndef TOFU_QUEST_SHELF_H
#define TOFU_QUEST_SHELF_H

#include "Define.h"
#include "QuestDef.h"

#include <string>
#include <vector>

class Player;

namespace TofuQuestShelf
{
    struct Entry
    {
        uint32 quest = 0;
        uint8 status = QUEST_STATUS_INCOMPLETE;
        bool explored = false;
        uint16 counts[QUEST_OBJECTIVES_COUNT] = {};
        uint16 playerCount = 0;
    };

    enum class Event
    {
        Shelved,   // a quest went from his log to his shelf
        TakenBack, // a shelved quest came back into his log (take, swap, or auto unshelve)
        Dropped    // .shelf drop: the shelved quest was abandoned for good
    };

    // Called for a real player's shelf changes while TofuQuestShelf.MirrorToBots is 1, on that player's map thread (only
    // queue work there). Return true when the listener copies the change to the player's bots; for Shelved, false makes
    // the shelf fire the core's quest abandon hook instead (mod-autonomous-altbots multibox then drops the quest from his
    // alts), as without a listener. One listener; a second call replaces the first.
    using Listener = bool (*)(Player* player, uint32 questId, Event event);
    void SetListener(Listener listener);

    // TofuQuestShelf.Enable is 1.
    bool Enabled();

    // The character's shelf, oldest shelved first.
    std::vector<Entry> Get(Player* player);

    // Takes a quest out of the log onto the shelf, or puts it back in the log with its progress. Empty on success, else why
    // not. Bots too.
    std::string Shelve(Player* player, uint32 questId);
    std::string TakeBack(Player* player, uint32 questId);

    // Frees a slot in a full quest log by shelving one quest (complete first, then the longest in the log). True when a slot
    // is free afterwards. Bots too.
    bool MakeRoom(Player* player);

    // Puts a quest on the shelf with the given progress, without it being in the log (replaces a shelved copy).
    void Put(Player* player, Entry const& entry);

    // Abandons one shelved quest, or all of them (status and quest items go), without telling the listener.
    bool Drop(Player* player, uint32 questId);
    uint32 Clear(Player* player);
}

#endif
