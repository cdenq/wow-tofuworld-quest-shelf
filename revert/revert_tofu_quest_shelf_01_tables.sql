-- Revert of data/sql/db-characters/tofu_quest_shelf_01_tables.sql. Schema: acore_characters.
-- Run only after the module is removed from the build (else the updater creates the tables again at the next start). Every shelved quest is lost: take them back first (.shelf take) if they matter.
DROP TABLE IF EXISTS `tofu_quest_shelf`;
DROP TABLE IF EXISTS `tofu_quest_shelf_entered`;
DROP TABLE IF EXISTS `tofu_quest_shelf_settings`;
