/*
 * mod-tofu-quest-shelf (Tofu Worldview): a quest shelf beside the 25-slot quest log.
 *
 * Shelving a quest clears its log slot and keeps its status (Player::getQuestStatusMap) and its items. The core gives
 * credit only to quests in a slot, so a shelved quest is paused; everything that reads the status still sees it as held:
 * its giver does not offer it again, and a completed one is turned in at its ender straight from the shelf. Taking it
 * back writes it into a free slot. acore_characters.tofu_quest_shelf says which quests are shelved, with the progress
 * they had when they were shelved. The core fills the 25 slots in row order at login, so RebuildLog sorts them out then.
 * A row whose quest has no status (shelved before the status was kept, with no bag room for its source item since) is
 * taken back by accepting the quest again; the accept hook restores its progress.
 *
 * - Auto shelve: with core patch 0005 (Tofu.Quests.LogFullHook = 1), accepting a quest with a full log shelves one quest
 *   first: a completed one before an incomplete one, the one that has been in the log the longest first.
 * - Auto unshelve: after a quest is turned in, shelved quests come back into the free slots, the longest shelved first
 *   (on the player's next update, so a chain's follow-up quest takes its slot first).
 * - Both are per character switches (.shelf auto, .shelf overflow), kept in tofu_quest_shelf_settings.
 * - Bots: a bot's shelf is the character's own shelf, the one a player sees when he logs in on it. While it runs as a bot
 *   it has no addon and no commands and changes only through TofuQuestShelf.h, which mod-tofubots-adjustments uses to
 *   make its bots follow their master's shelf and shelve a quest when their log is full. A real player's shelve, take back, and drop go to the listener
 *   (TofuQuestShelf::SetListener); with none, or when it declines, a shelve fires the core's quest abandon hook, so
 *   mod-autonomous-altbots multibox drops the quest from the player's alts. TofuQuestShelf.MirrorToBots = 0 turns both off.
 * - Client: the TofuQuestShelf addon (addon/TofuQuestShelf) reads hidden addon whispers with the prefix TofuShelf and
 *   sends .shelf commands on the core's addon command channel.
 */

#include "Chat.h"
#include "CommandScript.h"
#include "Config.h"
#include "DBCStores.h"
#include "DatabaseEnv.h"
#include "GameTime.h"
#include "Log.h"
#include "ObjectMgr.h"
#include "Player.h"
#include "QuestDef.h"
#include "ScriptMgr.h"
#include "StringFormat.h"
#include "TofuQuestShelf.h"
#include "WorldPacket.h"
#include "WorldSession.h"

#include <algorithm>
#include <cctype>
#include <mutex>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>

using namespace Acore::ChatCommands;

namespace
{
struct ShelfConfig
{
    bool enable = false;
    uint32 maxShelved = 0;  // 0: no limit
    bool mirrorToBots = true;
    bool defaultAutoUnshelve = true;
    bool defaultAutoShelve = true;
};

ShelfConfig g_Config;

struct ShelfEntry
{
    uint32 quest = 0;
    uint8 status = QUEST_STATUS_INCOMPLETE;
    bool explored = false;
    uint16 counts[QUEST_OBJECTIVES_COUNT] = {};
    uint16 playerCount = 0;
    uint32 shelvedAt = 0;
};

struct CharacterShelf
{
    std::vector<ShelfEntry> shelf;                  // oldest shelved first
    std::unordered_map<uint32, uint32> entered;     // quest -> when it last entered the log
    bool autoUnshelve = true;
    bool autoShelve = true;
    bool pendingUnshelve = false;
};

// Hooks for one player run on that player's map thread, the startup and config hooks on the world thread. The lock
// is held only while the map is read or changed, never across a core call that can call back into these hooks.
std::recursive_mutex g_Mutex;
std::unordered_map<ObjectGuid::LowType, CharacterShelf> g_Shelves;
// Characters with shelf rows, read at startup and grown by every shelve: a bot's login loads its shelf only when listed,
// so random bot logins cost no query.
std::unordered_set<ObjectGuid::LowType> g_HasRows;
TofuQuestShelf::Listener g_Listener = nullptr;
// Quests completed by reaching a spot (`areatrigger_involvedrelation`), read once at startup: a quest with
// QUEST_SPECIAL_FLAGS_EXPLORATION_OR_EVENT that is not listed is completed by a script event (escorts, scripted events)
// and is never shelved.
std::unordered_set<uint32> g_ExplorationQuests;

char const* const ADDON_PREFIX = "TofuShelf";

bool IsRealPlayer(Player* player)
{
    return player && player->GetSession() && !player->GetSession()->IsHeadless();
}

bool Active(Player* player)
{
    return g_Config.enable && IsRealPlayer(player);
}

// A real player's shelf changed: the listener (mod-tofubots-adjustments) copies it to his bots. False when there is none,
// or it declines.
bool Tell(Player* player, uint32 questId, TofuQuestShelf::Event event)
{
    if (!g_Config.mirrorToBots || !IsRealPlayer(player))
        return false;
    TofuQuestShelf::Listener listener;
    {
        std::lock_guard lock(g_Mutex);
        listener = g_Listener;
    }
    return listener && listener(player, questId, event);
}

uint32 Now()
{
    return uint32(GameTime::GetGameTime().count());
}

std::string QuestLink(Quest const* quest, Player* player)
{
    int32 level = quest->GetQuestLevel();
    if (level <= 0)
        level = int32(player->GetLevel());
    return Acore::StringFormat("|cffffff00|Hquest:{}:{}|h[{}]|h|r", quest->GetQuestId(), level, quest->GetTitle());
}

void Notify(Player* player, std::string const& text)
{
    if (player && player->GetSession())
        ChatHandler(player->GetSession()).SendSysMessage(text);
}

// Hidden addon whisper to the player himself (as the core's addon command channel answers).
void SendAddon(Player* player, std::string const& body)
{
    if (!player || !player->GetSession() || player->GetSession()->IsSocketClosed())
        return;
    std::string text = std::string(ADDON_PREFIX) + "\t" + body;
    if (text.size() > 254)
        text.resize(254);
    WorldPacket data;
    ChatHandler::BuildChatPacket(data, CHAT_MSG_WHISPER, LANG_ADDON, player, player, text);
    player->GetSession()->SendPacket(&data);
}

// '^' separates the fields of an addon line, so it never appears inside one.
std::string AddonField(std::string text, std::size_t limit)
{
    std::replace(text.begin(), text.end(), '^', ' ');
    std::replace(text.begin(), text.end(), '\t', ' ');
    if (text.size() > limit)
        text.resize(limit);
    return text;
}

std::string ZoneName(Quest const* quest, Player* player)
{
    int32 const zone = quest->GetZoneOrSort();
    if (zone <= 0)
        return "";
    AreaTableEntry const* area = sAreaTableStore.LookupEntry(uint32(zone));
    if (!area)
        return "";
    char const* name = area->area_name[player->GetSession()->GetSessionDbcLocale()];
    if (!name || !*name)
        name = area->area_name[LOCALE_enUS];
    return name ? name : "";
}

// The quest's status data when the character holds the quest (in the log or on the shelf), else nullptr.
QuestStatusData* HeldStatus(Player* player, uint32 questId)
{
    QuestStatusMap& statusMap = player->getQuestStatusMap();
    auto it = statusMap.find(questId);
    if (it == statusMap.end())
        return nullptr;
    QuestStatus const status = it->second.Status;
    return status == QUEST_STATUS_COMPLETE || status == QUEST_STATUS_INCOMPLETE || status == QUEST_STATUS_FAILED ? &it->second
                                                                                                                  : nullptr;
}

void CopyStatus(ShelfEntry& entry, QuestStatusData const& data)
{
    entry.status = uint8(data.Status);
    entry.explored = data.Explored;
    for (uint8 i = 0; i < QUEST_OBJECTIVES_COUNT; ++i)
        entry.counts[i] = data.CreatureOrGOCount[i];
    entry.playerCount = data.PlayerCount;
}

// The entry with the quest's progress as it is now.
ShelfEntry Live(Player* player, ShelfEntry entry)
{
    if (QuestStatusData const* data = HeldStatus(player, entry.quest))
        CopyStatus(entry, *data);
    return entry;
}

// "3/8, 1/1": the saved kill and object counts, the items now in the bags and bank, and the player kills.
std::string Progress(ShelfEntry const& entry, Quest const* quest, Player* player)
{
    std::string out;
    auto add = [&out](uint32 have, uint32 need)
    {
        if (!out.empty())
            out += ", ";
        out += Acore::StringFormat("{}/{}", std::min(have, need), need);
    };
    for (uint8 i = 0; i < QUEST_OBJECTIVES_COUNT; ++i)
        if (quest->RequiredNpcOrGo[i] != 0 && quest->RequiredNpcOrGoCount[i] > 0)
            add(entry.counts[i], quest->RequiredNpcOrGoCount[i]);
    for (uint8 i = 0; i < QUEST_ITEM_OBJECTIVES_COUNT; ++i)
        if (quest->RequiredItemId[i] && quest->RequiredItemCount[i] > 0)
            add(player->GetItemCount(quest->RequiredItemId[i], true), quest->RequiredItemCount[i]);
    if (quest->GetPlayersSlain())
        add(entry.playerCount, quest->GetPlayersSlain());
    return out;
}

// The whole shelf for the addon: B (begin), one Q line per shelved quest, E (end, with the settings).
void SendSync(Player* player)
{
    std::vector<ShelfEntry> shelf;
    bool autoUnshelve = g_Config.defaultAutoUnshelve;
    bool autoShelve = g_Config.defaultAutoShelve;
    {
        std::lock_guard lock(g_Mutex);
        auto it = g_Shelves.find(player->GetGUID().GetCounter());
        if (it != g_Shelves.end())
        {
            shelf = it->second.shelf;
            autoUnshelve = it->second.autoUnshelve;
            autoShelve = it->second.autoShelve;
        }
    }

    SendAddon(player, "B");
    for (ShelfEntry const& saved : shelf)
    {
        ShelfEntry const entry = Live(player, saved);
        Quest const* quest = sObjectMgr->GetQuestTemplate(entry.quest);
        if (!quest)
            continue;
        int32 level = quest->GetQuestLevel();
        if (level <= 0)
            level = int32(player->GetLevel());
        SendAddon(player, Acore::StringFormat("Q^{}^{}^{}^{}^{}^{}", entry.quest, level,
                                              entry.status == QUEST_STATUS_COMPLETE ? 1 : 0,
                                              AddonField(ZoneName(quest, player), 40), AddonField(quest->GetTitle(), 70),
                                              AddonField(Progress(entry, quest, player), 90)));
    }
    SendAddon(player, Acore::StringFormat("E^{}^{}^{}^{}^{}", autoUnshelve ? 1 : 0, autoShelve ? 1 : 0,
                                          shelf.size(), g_Config.maxShelved, g_Config.enable ? 1 : 0));
}

CharacterShelf* Find(ObjectGuid::LowType guid)
{
    auto it = g_Shelves.find(guid);
    return it == g_Shelves.end() ? nullptr : &it->second;
}

bool IsShelved(Player* player, uint32 questId)
{
    std::lock_guard lock(g_Mutex);
    CharacterShelf* data = Find(player->GetGUID().GetCounter());
    if (!data)
        return false;
    return std::any_of(data->shelf.begin(), data->shelf.end(),
                       [questId](ShelfEntry const& entry) { return entry.quest == questId; });
}

void SaveEntered(ObjectGuid::LowType guid, uint32 questId, uint32 when)
{
    CharacterDatabase.Execute("REPLACE INTO `tofu_quest_shelf_entered` (`guid`, `quest`, `entered_at`) VALUES ({}, {}, {})",
                              guid, questId, when);
}

void DeleteEntered(ObjectGuid::LowType guid, uint32 questId)
{
    CharacterDatabase.Execute("DELETE FROM `tofu_quest_shelf_entered` WHERE `guid` = {} AND `quest` = {}", guid, questId);
}

void SaveShelfEntry(ObjectGuid::LowType guid, ShelfEntry const& e)
{
    {
        std::lock_guard lock(g_Mutex);
        g_HasRows.insert(guid);
    }
    CharacterDatabase.Execute(
        "REPLACE INTO `tofu_quest_shelf` (`guid`, `quest`, `status`, `explored`, `count1`, `count2`, `count3`, `count4`, "
        "`player_count`, `shelved_at`) VALUES ({}, {}, {}, {}, {}, {}, {}, {}, {}, {})",
        guid, e.quest, uint32(e.status), e.explored ? 1 : 0, e.counts[0], e.counts[1], e.counts[2], e.counts[3],
        e.playerCount, e.shelvedAt);
}

void DeleteShelfEntry(ObjectGuid::LowType guid, uint32 questId)
{
    CharacterDatabase.Execute("DELETE FROM `tofu_quest_shelf` WHERE `guid` = {} AND `quest` = {}", guid, questId);
}

void SaveSettings(ObjectGuid::LowType guid, CharacterShelf const& data)
{
    CharacterDatabase.Execute(
        "REPLACE INTO `tofu_quest_shelf_settings` (`guid`, `auto_unshelve`, `auto_shelve`) VALUES ({}, {}, {})", guid,
        data.autoUnshelve ? 1 : 0, data.autoShelve ? 1 : 0);
}

// Why a quest in the log cannot be shelved, or empty when it can.
std::string CannotShelve(Player* player, Quest const* quest)
{
    if (quest->HasSpecialFlag(QUEST_SPECIAL_FLAGS_TIMED))
        return "it is timed";
    if (quest->HasFlag(QUEST_FLAGS_STAY_ALIVE))
        return "it fails when you die";
    if (quest->GetSrcSpell() > 0)
        return "its quest giver put a spell on you for it";
    if (player->GetQuestStatus(quest->GetQuestId()) == QUEST_STATUS_FAILED)
        return "it has failed";
    if (quest->HasSpecialFlag(QUEST_SPECIAL_FLAGS_EXPLORATION_OR_EVENT) && !g_ExplorationQuests.count(quest->GetQuestId()))
        return "it is an escort or scripted event quest";
    return "";
}

void UpdatePvPFlag(Player* player, Quest const* quest)
{
    if (!quest->HasFlag(QUEST_FLAGS_FLAGS_PVP))
        return;
    player->pvpInfo.IsHostile = player->pvpInfo.IsInHostileArea || player->HasPvPForcingQuest();
    player->UpdatePvPState();
}

// Item objectives are counted only while a quest is in a slot: counts them again from the bags and bank (as
// Player::AdjustQuestReqItemCount) and sets the quest complete or incomplete to match.
void Recount(Player* player, Quest const* quest)
{
    uint32 const questId = quest->GetQuestId();
    QuestStatusData* data = HeldStatus(player, questId);
    if (!data || data->Status == QUEST_STATUS_FAILED)
        return;
    bool missing = false;
    if (quest->HasSpecialFlag(QUEST_SPECIAL_FLAGS_DELIVER))
        for (uint8 i = 0; i < QUEST_ITEM_OBJECTIVES_COUNT; ++i)
            if (uint32 const need = quest->RequiredItemCount[i])
            {
                data->ItemCount[i] = uint16(std::min(player->GetItemCount(quest->RequiredItemId[i], true), need));
                missing = missing || data->ItemCount[i] < need;
            }
    player->GetQuestStatusSaveMap()[questId] = true;
    if (data->Status == QUEST_STATUS_COMPLETE && missing)
        player->IncompleteQuest(questId);
    else if (data->Status == QUEST_STATUS_INCOMPLETE && player->CanCompleteQuest(questId))
        player->CompleteQuest(questId);
}

// Shows a held quest in a log slot, as Player::_LoadQuestStatus does.
void FillSlot(Player* player, uint16 slot, Quest const* quest, QuestStatusData const& data)
{
    uint32 timer = 0;
    if (quest->HasSpecialFlag(QUEST_SPECIAL_FLAGS_TIMED))
        timer = Now() + data.Timer / IN_MILLISECONDS;
    player->SetQuestSlot(slot, quest->GetQuestId(), timer);
    if (data.Status == QUEST_STATUS_COMPLETE)
        player->SetQuestSlotState(slot, QUEST_STATE_COMPLETE);
    else if (data.Status == QUEST_STATUS_FAILED)
        player->SetQuestSlotState(slot, QUEST_STATE_FAIL);
    for (uint8 i = 0; i < QUEST_OBJECTIVES_COUNT; ++i)
        if (data.CreatureOrGOCount[i])
            player->SetQuestSlotCounter(slot, i, data.CreatureOrGOCount[i]);
    if (data.PlayerCount)
        player->SetQuestSlotCounter(slot, QUEST_PVP_KILL_SLOT, data.PlayerCount);
}

// Gives the character a shelved quest's status from its saved progress, with its source item, when it has none: a quest
// shelved before the status was kept, or one copied onto a bot's shelf. False when its source item does not fit or
// another quest of its exclusive group was taken since; it then stays a saved row.
bool Hold(Player* player, ShelfEntry const& entry)
{
    if (HeldStatus(player, entry.quest))
        return true;
    Quest const* quest = sObjectMgr->GetQuestTemplate(entry.quest);
    if (!quest || !player->SatisfyQuestExclusiveGroup(quest, false))
        return false;
    if (uint32 const itemId = quest->GetSrcItemId())
        if (player->GetItemCount(itemId, true) < std::max<uint32>(quest->GetSrcItemCount(), 1) && !player->GiveQuestSourceItem(quest))
            return false;

    QuestStatusData& data = player->getQuestStatusMap()[entry.quest];
    data.Status = entry.status == QUEST_STATUS_FAILED ? QUEST_STATUS_FAILED : QUEST_STATUS_INCOMPLETE;
    // A quest a script completed by event (no explored flag set) was complete when it was shelved.
    data.Explored = entry.explored ||
                    (entry.status == QUEST_STATUS_COMPLETE && quest->HasSpecialFlag(QUEST_SPECIAL_FLAGS_EXPLORATION_OR_EVENT));
    data.Timer = 0;
    for (uint8 i = 0; i < QUEST_OBJECTIVES_COUNT; ++i)
        data.CreatureOrGOCount[i] = entry.counts[i];
    data.PlayerCount = entry.playerCount;
    player->GetQuestStatusSaveMap()[entry.quest] = true;
    Recount(player, quest);
    return true;
}

// Takes a shelved quest's status and quest items away, as an abandon does (WorldSession::HandleQuestLogRemoveQuest),
// without the abandon achievement count. False when its source item cannot be taken (equipped, for example) and force is
// not set.
bool Abandon(Player* player, uint32 questId, bool force)
{
    if (HeldStatus(player, questId) && !player->TakeQuestSourceItem(questId, !force) && !force)
        return false;
    player->AbandonQuest(questId);
    if (HeldStatus(player, questId))
        player->RemoveActiveQuest(questId);
    return true;
}

// Takes a quest out of the log and puts it on the shelf. Empty on success, else why not.
std::string Shelve(Player* player, uint32 questId)
{
    Quest const* quest = sObjectMgr->GetQuestTemplate(questId);
    if (!quest)
        return "that quest does not exist";
    uint16 const slot = player->FindQuestSlot(questId);
    if (slot >= MAX_QUEST_LOG_SIZE)
        return "it is not in your quest log";
    std::string why = CannotShelve(player, quest);
    if (!why.empty())
        return why;
    if (g_Config.maxShelved)
    {
        std::lock_guard lock(g_Mutex);
        CharacterShelf* data = Find(player->GetGUID().GetCounter());
        if (data && data->shelf.size() >= g_Config.maxShelved)
            return Acore::StringFormat("your shelf is full ({} quests)", g_Config.maxShelved);
    }
    QuestStatusData const* status = HeldStatus(player, questId);
    if (!status)
        return "it is not in your quest log";

    ShelfEntry entry;
    entry.quest = questId;
    entry.shelvedAt = Now();
    CopyStatus(entry, *status);

    // Only the slot goes: the status and the quest's items stay (see the top of this file).
    player->SetQuestSlot(slot, 0);
    player->GetQuestStatusSaveMap()[questId] = true;
    UpdatePvPFlag(player, quest);
    player->SendQuestUpdate(questId);

    ObjectGuid::LowType const guid = player->GetGUID().GetCounter();
    {
        std::lock_guard lock(g_Mutex);
        CharacterShelf& data = g_Shelves[guid];
        std::erase_if(data.shelf, [questId](ShelfEntry const& e) { return e.quest == questId; });
        data.shelf.push_back(entry);
        data.entered.erase(questId);
    }
    SaveShelfEntry(guid, entry);
    DeleteEntered(guid, questId);

    // The listener (mod-tofubots-adjustments) shelves the bots' copies; without it, mod-autonomous-altbots multibox drops
    // the quest from the alts, as an abandon.
    if (g_Config.mirrorToBots && IsRealPlayer(player) && !Tell(player, questId, TofuQuestShelf::Event::Shelved))
        sScriptMgr->OnPlayerQuestAbandon(player, questId);

    LOG_INFO("module", "mod-tofu-quest-shelf: {} shelved quest {}", player->GetName(), questId);
    return "";
}

// Why a shelved quest cannot be taken back, a full log aside; empty when it can.
std::string CannotTake(Player* player, Quest const* quest)
{
    if (HeldStatus(player, quest->GetQuestId()))
        return "";
    if (!player->CanTakeQuest(quest, false))
        return "you cannot take it right now";
    return "";
}

// Puts a shelved quest back in the log with its progress. Empty on success, else why not.
std::string Unshelve(Player* player, uint32 questId)
{
    if (!IsShelved(player, questId))
        return "it is not on your shelf";
    Quest const* quest = sObjectMgr->GetQuestTemplate(questId);
    if (!quest)
        return "that quest no longer exists";
    if (player->FindQuestSlot(questId) < MAX_QUEST_LOG_SIZE)
        return "it is already in your quest log";
    uint16 const slot = player->FindQuestSlot(0);
    if (slot >= MAX_QUEST_LOG_SIZE)
        return "your quest log is full";
    std::string const why = CannotTake(player, quest);
    if (!why.empty())
        return why;

    if (!HeldStatus(player, questId))
    {
        // A saved row with no status: accepted again, and the accept hook restores its progress.
        if (!player->CanAddQuest(quest, false))
            return "your bags have no room for its quest item";
        player->AddQuestAndCheckCompletion(quest, nullptr);
        if (player->FindQuestSlot(questId) >= MAX_QUEST_LOG_SIZE)
            return "the server did not add it";
    }
    else
    {
        FillSlot(player, slot, quest, *HeldStatus(player, questId));
        Recount(player, quest);
        UpdatePvPFlag(player, quest);
        player->SendQuestUpdate(questId);
        ObjectGuid::LowType const guid = player->GetGUID().GetCounter();
        {
            std::lock_guard lock(g_Mutex);
            if (CharacterShelf* data = Find(guid))
                std::erase_if(data->shelf, [questId](ShelfEntry const& e) { return e.quest == questId; });
        }
        DeleteShelfEntry(guid, questId);
        // Other modules see a take back as an accept (mod-autonomous-altbots multibox gives the quest to alts that lack
        // it, the bot quest tally counts it); this module's own accept hook notes when it entered the log.
        sScriptMgr->OnPlayerQuestAccept(player, quest);
        Tell(player, questId, TofuQuestShelf::Event::TakenBack);
    }
    LOG_INFO("module", "mod-tofu-quest-shelf: {} took quest {} back from the shelf", player->GetName(), questId);
    return "";
}

// At login the core gives the first 25 held quests a slot in row order, shelved or not, and leaves the rest without one.
// Shelved quests give up their slot and get a status when they have none; quests that belong in the log get the free
// slots. One that finds no slot (accepted while the module was off) goes to the shelf.
void RebuildLog(Player* player, std::vector<ShelfEntry>& shelf)
{
    std::unordered_set<uint32> shelved;
    for (ShelfEntry const& entry : shelf)
    {
        shelved.insert(entry.quest);
        if (uint16 const slot = player->FindQuestSlot(entry.quest); slot < MAX_QUEST_LOG_SIZE)
            player->SetQuestSlot(slot, 0);
        if (!Hold(player, entry))
            LOG_INFO("module", "mod-tofu-quest-shelf: {} keeps quest {} as a saved row (no bag room for its item, or another quest of its group was taken)",
                     player->GetName(), entry.quest);
    }

    std::vector<uint32> unplaced;
    for (auto const& [questId, data] : player->getQuestStatusMap())
        if (!shelved.count(questId) && HeldStatus(player, questId) && player->FindQuestSlot(questId) >= MAX_QUEST_LOG_SIZE)
            unplaced.push_back(questId);
    std::sort(unplaced.begin(), unplaced.end());
    for (uint32 questId : unplaced)
    {
        Quest const* quest = sObjectMgr->GetQuestTemplate(questId);
        if (!quest)
            continue;
        if (uint16 const slot = player->FindQuestSlot(0); slot < MAX_QUEST_LOG_SIZE)
        {
            FillSlot(player, slot, quest, *HeldStatus(player, questId));
            Recount(player, quest);
            continue;
        }
        ShelfEntry entry;
        entry.quest = questId;
        entry.shelvedAt = Now();
        CopyStatus(entry, *HeldStatus(player, questId));
        shelf.push_back(entry);
        SaveShelfEntry(player->GetGUID().GetCounter(), entry);
    }
}

// The quest the log gives up when it is full: completed before incomplete, then the one longest in the log (quests
// from before the module have no time and count as oldest), then the lowest slot.
std::vector<uint32> ShelveCandidates(Player* player)
{
    struct Candidate
    {
        uint32 quest;
        bool complete;
        uint32 entered;
        uint16 slot;
    };
    std::vector<Candidate> candidates;
    std::unordered_map<uint32, uint32> entered;
    {
        std::lock_guard lock(g_Mutex);
        if (CharacterShelf* data = Find(player->GetGUID().GetCounter()))
            entered = data->entered;
    }
    for (uint16 slot = 0; slot < MAX_QUEST_LOG_SIZE; ++slot)
    {
        uint32 const questId = player->GetQuestSlotQuestId(slot);
        Quest const* quest = questId ? sObjectMgr->GetQuestTemplate(questId) : nullptr;
        if (!quest || !CannotShelve(player, quest).empty())
            continue;
        auto it = entered.find(questId);
        candidates.push_back({ questId, player->GetQuestStatus(questId) == QUEST_STATUS_COMPLETE,
                               it == entered.end() ? 0 : it->second, slot });
    }
    std::sort(candidates.begin(), candidates.end(), [](Candidate const& a, Candidate const& b)
    {
        if (a.complete != b.complete)
            return a.complete;
        if (a.entered != b.entered)
            return a.entered < b.entered;
        return a.slot < b.slot;
    });
    std::vector<uint32> out;
    for (Candidate const& candidate : candidates)
        out.push_back(candidate.quest);
    return out;
}

std::string QuestName(uint32 questId, Player* player);

// Frees one quest log slot for an accept when the log is full and the character shelves on a full log: shelves the
// first candidate (complete first, then longest in the log). True when a slot is free afterwards. Bots too (their own
// log-full accepts never get here: see OnPlayerQuestLogFull).
bool MakeRoom(Player* player)
{
    if (player->FindQuestSlot(0) < MAX_QUEST_LOG_SIZE)
        return true;
    if (!g_Config.enable)
        return false;
    {
        std::lock_guard lock(g_Mutex);
        CharacterShelf* data = Find(player->GetGUID().GetCounter());
        if (!(data ? data->autoShelve : g_Config.defaultAutoShelve))
            return false;
    }
    for (uint32 questId : ShelveCandidates(player))
    {
        if (!Shelve(player, questId).empty())
            continue;
        if (IsRealPlayer(player))
        {
            Notify(player, "Your quest log is full, so " + QuestName(questId, player) + " went to your quest shelf.");
            SendSync(player);
        }
        return true;
    }
    return false;
}

// Fills the free slots from the shelf, longest shelved first; skips quests that cannot come back now.
void AutoUnshelve(Player* player)
{
    std::vector<uint32> order;
    {
        std::lock_guard lock(g_Mutex);
        CharacterShelf* data = Find(player->GetGUID().GetCounter());
        if (!data)
            return;
        for (ShelfEntry const& entry : data->shelf)
            order.push_back(entry.quest);
    }
    bool changed = false;
    for (uint32 questId : order)
    {
        if (player->FindQuestSlot(0) >= MAX_QUEST_LOG_SIZE)
            break;
        if (Unshelve(player, questId).empty())
        {
            changed = true;
            if (Quest const* quest = sObjectMgr->GetQuestTemplate(questId))
                Notify(player, "Back from your quest shelf: " + QuestLink(quest, player) + ".");
        }
    }
    if (changed)
        SendSync(player);
}

// Real players: shelf, entered times, and switches. Bots (hidden shelf): the shelf only.
void LoadCharacter(Player* player, bool real)
{
    ObjectGuid::LowType const guid = player->GetGUID().GetCounter();
    CharacterShelf data;
    data.autoUnshelve = g_Config.defaultAutoUnshelve;
    data.autoShelve = g_Config.defaultAutoShelve;

    if (QueryResult result = CharacterDatabase.Query(
            "SELECT `quest`, `status`, `explored`, `count1`, `count2`, `count3`, `count4`, `player_count`, `shelved_at` "
            "FROM `tofu_quest_shelf` WHERE `guid` = {} ORDER BY `shelved_at`, `quest`", guid))
    {
        do
        {
            Field* fields = result->Fetch();
            ShelfEntry entry;
            entry.quest = fields[0].Get<uint32>();
            entry.status = fields[1].Get<uint8>();
            entry.explored = fields[2].Get<uint8>() != 0;
            for (uint8 i = 0; i < QUEST_OBJECTIVES_COUNT; ++i)
                entry.counts[i] = fields[3 + i].Get<uint16>();
            entry.playerCount = fields[7].Get<uint16>();
            entry.shelvedAt = fields[8].Get<uint32>();

            // Gone from the game, or turned in: no longer shelved.
            Quest const* quest = sObjectMgr->GetQuestTemplate(entry.quest);
            if (!quest || (!quest->IsRepeatable() && player->GetQuestRewardStatus(entry.quest)))
            {
                DeleteShelfEntry(guid, entry.quest);
                continue;
            }
            data.shelf.push_back(entry);
        } while (result->NextRow());
    }

    RebuildLog(player, data.shelf);

    if (!real)
    {
        std::lock_guard lock(g_Mutex);
        g_Shelves[guid] = std::move(data);
        return;
    }

    if (QueryResult result = CharacterDatabase.Query(
            "SELECT `quest`, `entered_at` FROM `tofu_quest_shelf_entered` WHERE `guid` = {}", guid))
    {
        do
        {
            Field* fields = result->Fetch();
            uint32 const questId = fields[0].Get<uint32>();
            if (player->FindQuestSlot(questId) < MAX_QUEST_LOG_SIZE)
                data.entered[questId] = fields[1].Get<uint32>();
            else
                DeleteEntered(guid, questId);
        } while (result->NextRow());
    }

    if (QueryResult result = CharacterDatabase.Query(
            "SELECT `auto_unshelve`, `auto_shelve` FROM `tofu_quest_shelf_settings` WHERE `guid` = {}", guid))
    {
        Field* fields = result->Fetch();
        data.autoUnshelve = fields[0].Get<uint8>() != 0;
        data.autoShelve = fields[1].Get<uint8>() != 0;
    }

    std::lock_guard lock(g_Mutex);
    g_Shelves[guid] = std::move(data);
}

// A quest id from "123", a quest link (|Hquest:123:...), or "[...]" text after either.
uint32 ParseQuest(std::string_view text)
{
    std::size_t pos = text.find("quest:");
    pos = pos == std::string_view::npos ? 0 : pos + 6;
    while (pos < text.size() && !std::isdigit(static_cast<unsigned char>(text[pos])))
        ++pos;
    uint32 id = 0;
    while (pos < text.size() && std::isdigit(static_cast<unsigned char>(text[pos])) && id < 100000000)
        id = id * 10 + uint32(text[pos++] - '0');
    return id;
}

std::string QuestName(uint32 questId, Player* player)
{
    if (Quest const* quest = sObjectMgr->GetQuestTemplate(questId))
        return QuestLink(quest, player);
    return Acore::StringFormat("quest {}", questId);
}
}  // namespace

namespace TofuQuestShelf
{
void SetListener(Listener listener)
{
    std::lock_guard lock(g_Mutex);
    g_Listener = listener;
}

bool Enabled()
{
    return g_Config.enable;
}

std::vector<Entry> Get(Player* player)
{
    std::vector<Entry> out;
    if (!player)
        return out;
    std::lock_guard lock(g_Mutex);
    if (CharacterShelf* data = Find(player->GetGUID().GetCounter()))
        for (ShelfEntry const& saved : data->shelf)
        {
            ShelfEntry const e = Live(player, saved);
            Entry entry;
            entry.quest = e.quest;
            entry.status = e.status;
            entry.explored = e.explored;
            for (uint8 i = 0; i < QUEST_OBJECTIVES_COUNT; ++i)
                entry.counts[i] = e.counts[i];
            entry.playerCount = e.playerCount;
            out.push_back(entry);
        }
    return out;
}

std::string Shelve(Player* player, uint32 questId)
{
    if (!g_Config.enable)
        return "the quest shelf is off";
    std::string const why = ::Shelve(player, questId);
    if (why.empty() && IsRealPlayer(player))
        SendSync(player);
    return why;
}

std::string TakeBack(Player* player, uint32 questId)
{
    if (!g_Config.enable)
        return "the quest shelf is off";
    return Unshelve(player, questId);
}

bool MakeRoom(Player* player)
{
    return player && ::MakeRoom(player);
}

void Put(Player* player, Entry const& entry)
{
    if (!player || !entry.quest)
        return;
    ShelfEntry e;
    e.quest = entry.quest;
    e.status = entry.status;
    e.explored = entry.explored;
    for (uint8 i = 0; i < QUEST_OBJECTIVES_COUNT; ++i)
        e.counts[i] = entry.counts[i];
    e.playerCount = entry.playerCount;
    e.shelvedAt = Now();
    ObjectGuid::LowType const guid = player->GetGUID().GetCounter();
    {
        std::lock_guard lock(g_Mutex);
        CharacterShelf& data = g_Shelves[guid];
        std::erase_if(data.shelf, [&e](ShelfEntry const& old) { return old.quest == e.quest; });
        data.shelf.push_back(e);
    }
    SaveShelfEntry(guid, e);
    if (uint16 const slot = player->FindQuestSlot(e.quest); slot < MAX_QUEST_LOG_SIZE)
        player->SetQuestSlot(slot, 0);
    Hold(player, e);
    if (IsRealPlayer(player))
        SendSync(player);
}

bool Drop(Player* player, uint32 questId)
{
    if (!player)
        return false;
    ObjectGuid::LowType const guid = player->GetGUID().GetCounter();
    bool removed = false;
    {
        std::lock_guard lock(g_Mutex);
        if (CharacterShelf* data = Find(guid))
            removed = std::erase_if(data->shelf, [questId](ShelfEntry const& e) { return e.quest == questId; }) > 0;
    }
    if (!removed)
        return false;
    Abandon(player, questId, true);
    DeleteShelfEntry(guid, questId);
    if (IsRealPlayer(player))
        SendSync(player);
    return true;
}

uint32 Clear(Player* player)
{
    if (!player)
        return 0;
    ObjectGuid::LowType const guid = player->GetGUID().GetCounter();
    std::vector<ShelfEntry> removed;
    {
        std::lock_guard lock(g_Mutex);
        if (CharacterShelf* data = Find(guid))
            removed.swap(data->shelf);
    }
    for (ShelfEntry const& entry : removed)
        Abandon(player, entry.quest, true);
    CharacterDatabase.Execute("DELETE FROM `tofu_quest_shelf` WHERE `guid` = {}", guid);
    if (IsRealPlayer(player))
        SendSync(player);
    return uint32(removed.size());
}
}  // namespace TofuQuestShelf

class TofuQuestShelfWorldScript : public WorldScript
{
public:
    TofuQuestShelfWorldScript() : WorldScript("TofuQuestShelfWorldScript", { WORLDHOOK_ON_AFTER_CONFIG_LOAD, WORLDHOOK_ON_STARTUP }) { }

    void OnAfterConfigLoad(bool /*reload*/) override
    {
        g_Config.enable = sConfigMgr->GetOption<bool>("TofuQuestShelf.Enable", false);
        g_Config.maxShelved = sConfigMgr->GetOption<uint32>("TofuQuestShelf.MaxShelved", 0);
        g_Config.mirrorToBots = sConfigMgr->GetOption<bool>("TofuQuestShelf.MirrorToBots", true);
        g_Config.defaultAutoUnshelve = sConfigMgr->GetOption<bool>("TofuQuestShelf.DefaultAutoUnshelve", true);
        g_Config.defaultAutoShelve = sConfigMgr->GetOption<bool>("TofuQuestShelf.DefaultAutoShelve", true);
    }

    void OnStartup() override
    {
        // Rows of characters that no longer exist.
        for (char const* table : { "tofu_quest_shelf", "tofu_quest_shelf_entered", "tofu_quest_shelf_settings" })
            CharacterDatabase.DirectExecute(Acore::StringFormat(
                "DELETE t FROM `{}` t LEFT JOIN `characters` c ON c.`guid` = t.`guid` WHERE c.`guid` IS NULL", table));
        if (QueryResult result = CharacterDatabase.Query("SELECT DISTINCT `guid` FROM `tofu_quest_shelf`"))
        {
            std::lock_guard lock(g_Mutex);
            do
                g_HasRows.insert(result->Fetch()[0].Get<uint32>());
            while (result->NextRow());
        }
        g_ExplorationQuests.clear();
        if (QueryResult result = WorldDatabase.Query("SELECT DISTINCT `quest` FROM `areatrigger_involvedrelation`"))
        {
            do
                g_ExplorationQuests.insert(result->Fetch()[0].Get<uint32>());
            while (result->NextRow());
        }
        if (g_Config.enable && !sConfigMgr->GetOption<bool>("Tofu.Quests.LogFullHook", false))
            LOG_WARN("module", "mod-tofu-quest-shelf: Tofu.Quests.LogFullHook is off in worldserver.conf (or core patch 0005 "
                               "is missing), so a full quest log refuses new quests instead of shelving one");
        LOG_INFO("module", "mod-tofu-quest-shelf: {} (max shelved {}, mirror to bots {})",
                 g_Config.enable ? "enabled" : "disabled", g_Config.maxShelved, g_Config.mirrorToBots ? "on" : "off");
    }
};

class TofuQuestShelfPlayerScript : public PlayerScript
{
public:
    TofuQuestShelfPlayerScript()
        : PlayerScript("TofuQuestShelfPlayerScript",
                       { PLAYERHOOK_ON_LOGIN, PLAYERHOOK_ON_LOGOUT, PLAYERHOOK_ON_UPDATE, PLAYERHOOK_ON_PLAYER_QUEST_ACCEPT,
                         PLAYERHOOK_ON_PLAYER_COMPLETE_QUEST, PLAYERHOOK_ON_QUEST_ABANDON, PLAYERHOOK_ON_DELETE_FROM_DB,
                         PLAYERHOOK_ON_QUEST_LOG_FULL })
    {
    }

    void OnPlayerLogin(Player* player) override
    {
        if (!g_Config.enable || !player)
            return;
        if (IsRealPlayer(player))
        {
            LoadCharacter(player, true);
            SendSync(player);
            return;
        }
        bool hasRows;
        {
            std::lock_guard lock(g_Mutex);
            hasRows = g_HasRows.count(player->GetGUID().GetCounter()) > 0;
        }
        if (hasRows)
            LoadCharacter(player, false);
    }

    void OnPlayerLogout(Player* player) override
    {
        if (!player)
            return;
        std::lock_guard lock(g_Mutex);
        g_Shelves.erase(player->GetGUID().GetCounter());
    }

    // After a turn-in, on the player's next update: the turn-in's own follow-ups (a chain's next quest) are done by then.
    void OnPlayerUpdate(Player* player, uint32 /*diff*/) override
    {
        if (!Active(player))
            return;
        {
            std::lock_guard lock(g_Mutex);
            CharacterShelf* data = Find(player->GetGUID().GetCounter());
            if (!data || !data->pendingUnshelve)
                return;
            data->pendingUnshelve = false;
            if (!data->autoUnshelve || data->shelf.empty())
                return;
        }
        AutoUnshelve(player);
    }

    // Any accept (the core adds the quest before this hook). A quest that was only a saved row on the shelf (no status)
    // was just added empty: it leaves the shelf and gets its saved progress back; for bots too.
    void OnPlayerQuestAccept(Player* player, Quest const* quest) override
    {
        if (!g_Config.enable || !player || !quest)
            return;
        bool const real = IsRealPlayer(player);
        uint32 const questId = quest->GetQuestId();
        ObjectGuid::LowType const guid = player->GetGUID().GetCounter();
        uint32 const now = Now();

        ShelfEntry entry;
        bool wasShelved = false;
        {
            std::lock_guard lock(g_Mutex);
            CharacterShelf* data = real ? &g_Shelves[guid] : Find(guid);
            if (!data)
                return;
            if (real)
                data->entered[questId] = now;
            auto it = std::find_if(data->shelf.begin(), data->shelf.end(),
                                   [questId](ShelfEntry const& e) { return e.quest == questId; });
            if (it != data->shelf.end())
            {
                entry = *it;
                data->shelf.erase(it);
                wasShelved = true;
            }
        }
        if (real)
            SaveEntered(guid, questId, now);
        if (!wasShelved)
            return;
        DeleteShelfEntry(guid, questId);

        uint16 const slot = player->FindQuestSlot(questId);
        QuestStatusMap& statusMap = player->getQuestStatusMap();
        auto status = statusMap.find(questId);
        if (slot >= MAX_QUEST_LOG_SIZE || status == statusMap.end())
            return;

        // As Player::_LoadQuestStatus sets a loaded quest's slot. Items are counted from the bags by AddQuest; the core
        // checks completion right after this hook (AddQuestAndCheckCompletion).
        QuestStatusData& data = status->second;
        for (uint8 i = 0; i < QUEST_OBJECTIVES_COUNT; ++i)
        {
            data.CreatureOrGOCount[i] = entry.counts[i];
            if (entry.counts[i])
                player->SetQuestSlotCounter(slot, i, entry.counts[i]);
        }
        data.PlayerCount = entry.playerCount;
        if (entry.playerCount)
            player->SetQuestSlotCounter(slot, QUEST_PVP_KILL_SLOT, entry.playerCount);
        // A quest a script completed by event (no explored flag set) was complete when it was shelved.
        data.Explored = entry.explored ||
                        (entry.status == QUEST_STATUS_COMPLETE && quest->HasSpecialFlag(QUEST_SPECIAL_FLAGS_EXPLORATION_OR_EVENT));
        player->GetQuestStatusSaveMap()[questId] = true;
        if (!real)
            return;
        SendSync(player);
        Tell(player, questId, TofuQuestShelf::Event::TakenBack);
    }

    void OnPlayerCompleteQuest(Player* player, Quest const* quest) override
    {
        if (!g_Config.enable || !player || !quest)
            return;
        bool const real = IsRealPlayer(player);
        uint32 const questId = quest->GetQuestId();
        ObjectGuid::LowType const guid = player->GetGUID().GetCounter();
        bool wasShelved = false;
        {
            std::lock_guard lock(g_Mutex);
            CharacterShelf* data = real ? &g_Shelves[guid] : Find(guid);
            if (!data)
                return;
            // Turned in straight from the shelf.
            wasShelved = std::erase_if(data->shelf, [questId](ShelfEntry const& e) { return e.quest == questId; }) > 0;
            if (real)
            {
                data->entered.erase(questId);
                data->pendingUnshelve = true;
            }
        }
        if (wasShelved)
        {
            DeleteShelfEntry(guid, questId);
            LOG_INFO("module", "mod-tofu-quest-shelf: {} turned in quest {} from the shelf", player->GetName(), questId);
        }
        if (!real)
            return;
        DeleteEntered(guid, questId);
        if (wasShelved)
            SendSync(player);
    }

    void OnPlayerQuestAbandon(Player* player, uint32 questId) override
    {
        if (!Active(player))
            return;
        ObjectGuid::LowType const guid = player->GetGUID().GetCounter();
        {
            std::lock_guard lock(g_Mutex);
            if (CharacterShelf* data = Find(guid))
                data->entered.erase(questId);
        }
        DeleteEntered(guid, questId);
    }

    void OnPlayerDeleteFromDB(CharacterDatabaseTransaction trans, uint32 guid) override
    {
        trans->Append("DELETE FROM `tofu_quest_shelf` WHERE `guid` = {}", guid);
        trans->Append("DELETE FROM `tofu_quest_shelf_entered` WHERE `guid` = {}", guid);
        trans->Append("DELETE FROM `tofu_quest_shelf_settings` WHERE `guid` = {}", guid);
    }

    // Core patch 0005: the log is full and the player accepts a quest he can take. Real players only: whoever runs a bot
    // decides whether it shelves (TofuQuestShelf::MakeRoom), so random bots do not fill the table.
    bool OnPlayerQuestLogFull(Player* player, Quest const* quest) override
    {
        if (!quest || !Active(player))
            return false;
        return MakeRoom(player);
    }
};

class TofuQuestShelfCommandScript : public CommandScript
{
public:
    TofuQuestShelfCommandScript() : CommandScript("TofuQuestShelfCommandScript") { }

    ChatCommandTable GetCommands() const override
    {
        static ChatCommandTable shelfCommandTable =
        {
            { "", HandleList, SEC_PLAYER, Console::No },
            { "list", HandleList, SEC_PLAYER, Console::No },
            { "add", HandleAdd, SEC_PLAYER, Console::No },
            { "take", HandleTake, SEC_PLAYER, Console::No },
            { "swap", HandleSwap, SEC_PLAYER, Console::No },
            { "drop", HandleDrop, SEC_PLAYER, Console::No },
            { "auto", HandleAuto, SEC_PLAYER, Console::No },
            { "overflow", HandleOverflow, SEC_PLAYER, Console::No },
            { "sync", HandleSync, SEC_PLAYER, Console::No },
            { "room", HandleRoom, SEC_PLAYER, Console::No },
        };
        static ChatCommandTable commandTable =
        {
            { "shelf", shelfCommandTable },
        };
        return commandTable;
    }

    static Player* Ready(ChatHandler* handler)
    {
        Player* player = handler->GetSession() ? handler->GetSession()->GetPlayer() : nullptr;
        if (!player)
            return nullptr;
        if (!g_Config.enable)
        {
            Notify(player, "The quest shelf is off on this server.");
            return nullptr;
        }
        return player;
    }

    static bool Fail(ChatHandler* handler, Player* player, std::string const& text)
    {
        Notify(player, text);
        handler->SetSentErrorMessage(true);
        return false;
    }

    static bool HandleList(ChatHandler* handler)
    {
        Player* player = Ready(handler);
        if (!player)
            return true;
        std::vector<ShelfEntry> shelf;
        bool autoUnshelve = g_Config.defaultAutoUnshelve;
        bool autoShelve = g_Config.defaultAutoShelve;
        {
            std::lock_guard lock(g_Mutex);
            if (CharacterShelf* data = Find(player->GetGUID().GetCounter()))
            {
                shelf = data->shelf;
                autoUnshelve = data->autoUnshelve;
                autoShelve = data->autoShelve;
            }
        }
        if (shelf.empty())
            Notify(player, "Your quest shelf is empty.");
        else
        {
            Notify(player, Acore::StringFormat("Your quest shelf ({} quest{}):", shelf.size(), shelf.size() == 1 ? "" : "s"));
            for (ShelfEntry const& saved : shelf)
            {
                ShelfEntry const entry = Live(player, saved);
                Quest const* quest = sObjectMgr->GetQuestTemplate(entry.quest);
                if (!quest)
                    continue;
                std::string const progress = Progress(entry, quest, player);
                Notify(player, "  " + QuestLink(quest, player) +
                                   (entry.status == QUEST_STATUS_COMPLETE ? " (complete)" :
                                    progress.empty() ? "" : " (" + progress + ")"));
            }
        }
        Notify(player, Acore::StringFormat("Auto unshelve after a turn-in: {}. Shelve when the log is full: {}.",
                                           autoUnshelve ? "on" : "off", autoShelve ? "on" : "off"));
        SendSync(player);
        return true;
    }

    static bool HandleAdd(ChatHandler* handler, Tail args)
    {
        Player* player = Ready(handler);
        if (!player)
            return true;
        uint32 const questId = ParseQuest(args);
        if (!questId)
            return Fail(handler, player, "Usage: .shelf add <quest link or id>");
        std::string const why = Shelve(player, questId);
        if (!why.empty())
            return Fail(handler, player, "Could not shelve " + QuestName(questId, player) + ": " + why + ".");
        Notify(player, QuestName(questId, player) + " went to your quest shelf.");
        SendSync(player);
        return true;
    }

    static bool HandleTake(ChatHandler* handler, Tail args)
    {
        Player* player = Ready(handler);
        if (!player)
            return true;
        uint32 const questId = ParseQuest(args);
        if (!questId)
            return Fail(handler, player, "Usage: .shelf take <quest link or id>");
        std::string const why = Unshelve(player, questId);
        if (!why.empty())
            return Fail(handler, player, "Could not take " + QuestName(questId, player) + " off the shelf: " + why + ".");
        Notify(player, "Back from your quest shelf: " + QuestName(questId, player) + ".");
        SendSync(player);
        return true;
    }

    // .shelf swap <shelved quest> <quest in the log>
    static bool HandleSwap(ChatHandler* handler, Tail args)
    {
        Player* player = Ready(handler);
        if (!player)
            return true;
        std::string_view text = args;
        std::size_t split = text.find(' ');
        // A quest link holds no space before its "|h[" title, so split after the first link or number.
        if (std::size_t link = text.find("|h|r"); link != std::string_view::npos)
            split = link + 4;
        uint32 const shelvedId = ParseQuest(text.substr(0, split == std::string_view::npos ? text.size() : split));
        uint32 const logId = split == std::string_view::npos ? 0 : ParseQuest(text.substr(split));
        if (!shelvedId || !logId)
            return Fail(handler, player, "Usage: .shelf swap <shelved quest> <quest in your log>");
        if (!IsShelved(player, shelvedId))
            return Fail(handler, player, QuestName(shelvedId, player) + " is not on your quest shelf.");
        Quest const* shelvedQuest = sObjectMgr->GetQuestTemplate(shelvedId);
        if (!shelvedQuest || !CannotTake(player, shelvedQuest).empty())
            return Fail(handler, player, "You cannot take " + QuestName(shelvedId, player) + " right now.");
        std::string why = Shelve(player, logId);
        if (!why.empty())
            return Fail(handler, player, "Could not shelve " + QuestName(logId, player) + ": " + why + ".");
        why = Unshelve(player, shelvedId);
        if (!why.empty())
        {
            Notify(player, QuestName(logId, player) + " went to your quest shelf, but " + QuestName(shelvedId, player) +
                               " could not come back: " + why + ".");
            SendSync(player);
            handler->SetSentErrorMessage(true);
            return false;
        }
        Notify(player, "Swapped: " + QuestName(shelvedId, player) + " is back in your log, " + QuestName(logId, player) +
                           " is on your quest shelf.");
        SendSync(player);
        return true;
    }

    static bool HandleDrop(ChatHandler* handler, Tail args)
    {
        Player* player = Ready(handler);
        if (!player)
            return true;
        uint32 const questId = ParseQuest(args);
        if (!questId)
            return Fail(handler, player, "Usage: .shelf drop <quest link or id>");
        if (!IsShelved(player, questId))
            return Fail(handler, player, QuestName(questId, player) + " is not on your quest shelf.");
        if (!Abandon(player, questId, false))
            return Fail(handler, player, "Could not drop " + QuestName(questId, player) + ": its quest item cannot be taken back right now.");
        ObjectGuid::LowType const guid = player->GetGUID().GetCounter();
        {
            std::lock_guard lock(g_Mutex);
            if (CharacterShelf* data = Find(guid))
                std::erase_if(data->shelf, [questId](ShelfEntry const& e) { return e.quest == questId; });
        }
        DeleteShelfEntry(guid, questId);
        Tell(player, questId, TofuQuestShelf::Event::Dropped);
        Notify(player, QuestName(questId, player) + " was dropped from your quest shelf (abandoned).");
        LOG_INFO("module", "mod-tofu-quest-shelf: {} dropped quest {} from the shelf", player->GetName(), questId);
        SendSync(player);
        return true;
    }

    // .shelf room: frees one log slot before an accept (the addon sends it, because the client refuses to send an
    // accept while its log is full). Answers the addon with R^1 when a slot is free, R^0 when not.
    static bool HandleRoom(ChatHandler* handler)
    {
        Player* player = Ready(handler);
        if (!player)
        {
            if (handler->GetSession() && handler->GetSession()->GetPlayer())
                SendAddon(handler->GetSession()->GetPlayer(), "R^0");
            return true;
        }
        bool const room = MakeRoom(player);
        SendAddon(player, room ? "R^1" : "R^0");
        if (!room)
            Notify(player, "Your quest log is full and no quest in it could go to your quest shelf.");
        return true;
    }

    static bool SetSwitch(ChatHandler* handler, Tail args, bool unshelve)
    {
        Player* player = Ready(handler);
        if (!player)
            return true;
        std::string value(args);
        std::transform(value.begin(), value.end(), value.begin(), [](unsigned char c) { return std::tolower(c); });
        bool on;
        if (value == "on" || value == "1")
            on = true;
        else if (value == "off" || value == "0")
            on = false;
        else
            return Fail(handler, player, unshelve ? "Usage: .shelf auto on|off" : "Usage: .shelf overflow on|off");

        ObjectGuid::LowType const guid = player->GetGUID().GetCounter();
        CharacterShelf copy;
        {
            std::lock_guard lock(g_Mutex);
            CharacterShelf& data = g_Shelves[guid];
            (unshelve ? data.autoUnshelve : data.autoShelve) = on;
            copy = data;
        }
        SaveSettings(guid, copy);
        Notify(player, unshelve ? Acore::StringFormat("Auto unshelve after a turn-in: {}.", on ? "on" : "off") :
                                  Acore::StringFormat("Shelve a quest when the log is full: {}.", on ? "on" : "off"));
        SendSync(player);
        if (unshelve && on)
            AutoUnshelve(player);
        return true;
    }

    static bool HandleAuto(ChatHandler* handler, Tail args)
    {
        return SetSwitch(handler, args, true);
    }

    static bool HandleOverflow(ChatHandler* handler, Tail args)
    {
        return SetSwitch(handler, args, false);
    }

    static bool HandleSync(ChatHandler* handler)
    {
        if (Player* player = handler->GetSession() ? handler->GetSession()->GetPlayer() : nullptr)
            SendSync(player);
        return true;
    }
};

void AddSC_tofu_quest_shelf()
{
    new TofuQuestShelfWorldScript();
    new TofuQuestShelfPlayerScript();
    new TofuQuestShelfCommandScript();
}
