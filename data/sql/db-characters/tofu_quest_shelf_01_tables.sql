-- mod-tofu-quest-shelf: the quest shelf, when each quest entered the log, and each character's two shelf switches.
-- Schema: acore_characters. Applied by the worldserver updater as module SQL (state MODULE). Re-runnable: creates each table only when it is missing.
-- tofu_quest_shelf: one row per shelved quest with its saved progress (status, explored flag, the four kill or object counts, player kills) and when it was shelved; deleted when the quest comes back or is dropped.
-- tofu_quest_shelf_entered: when each quest in a character's log last entered it (accept or unshelve); a full log shelves the one longest in the log. Deleted at turn-in and abandon.
-- tofu_quest_shelf_settings: a row only once the character changed a switch (.shelf auto, .shelf overflow); without one, the conf defaults apply.
-- All rows go with the character (OnPlayerDeleteFromDB); orphans are purged at startup.
-- Check: SHOW TABLES FROM acore_characters LIKE 'tofu_quest_shelf%'; returns three rows.
-- Revert: revert/revert_tofu_quest_shelf_01_tables.sql (outside data/sql so the updater never applies it).
CREATE TABLE IF NOT EXISTS `tofu_quest_shelf` (
    `guid` INT UNSIGNED NOT NULL COMMENT 'characters.guid',
    `quest` INT UNSIGNED NOT NULL COMMENT 'quest_template.ID',
    `status` TINYINT UNSIGNED NOT NULL DEFAULT 3 COMMENT 'QuestStatus when shelved: 1 complete, 3 incomplete',
    `explored` TINYINT UNSIGNED NOT NULL DEFAULT 0,
    `count1` SMALLINT UNSIGNED NOT NULL DEFAULT 0,
    `count2` SMALLINT UNSIGNED NOT NULL DEFAULT 0,
    `count3` SMALLINT UNSIGNED NOT NULL DEFAULT 0,
    `count4` SMALLINT UNSIGNED NOT NULL DEFAULT 0,
    `player_count` SMALLINT UNSIGNED NOT NULL DEFAULT 0,
    `shelved_at` INT UNSIGNED NOT NULL DEFAULT 0 COMMENT 'unix time',
    PRIMARY KEY (`guid`, `quest`)
) ENGINE=InnoDB DEFAULT CHARSET=utf8mb4 COMMENT='mod-tofu-quest-shelf: shelved quests and their saved progress';

CREATE TABLE IF NOT EXISTS `tofu_quest_shelf_entered` (
    `guid` INT UNSIGNED NOT NULL COMMENT 'characters.guid',
    `quest` INT UNSIGNED NOT NULL COMMENT 'quest_template.ID',
    `entered_at` INT UNSIGNED NOT NULL DEFAULT 0 COMMENT 'unix time',
    PRIMARY KEY (`guid`, `quest`)
) ENGINE=InnoDB DEFAULT CHARSET=utf8mb4 COMMENT='mod-tofu-quest-shelf: when each quest last entered the quest log';

CREATE TABLE IF NOT EXISTS `tofu_quest_shelf_settings` (
    `guid` INT UNSIGNED NOT NULL COMMENT 'characters.guid',
    `auto_unshelve` TINYINT UNSIGNED NOT NULL DEFAULT 1,
    `auto_shelve` TINYINT UNSIGNED NOT NULL DEFAULT 1,
    PRIMARY KEY (`guid`)
) ENGINE=InnoDB DEFAULT CHARSET=utf8mb4 COMMENT='mod-tofu-quest-shelf: per-character shelf switches';
