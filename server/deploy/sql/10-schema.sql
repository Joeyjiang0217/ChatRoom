-- GENERATED FILE -- do not edit.
--
--   Regenerate with:  deploy/scripts/make-sql.sh
--   Source of truth:  server/odb/*.hxx, compiled by the ODB compiler into
--                     build/generated/*.sql
--
-- Executed once by the MySQL image, from /docker-entrypoint-initdb.d, and only
-- while the data directory is empty. The DROP TABLE statements ODB emits are
-- therefore harmless here -- but they are also the reason this file must never
-- be run as a migration against a database that already holds anything.

-- user ------------------------------------------------------------

DROP TABLE IF EXISTS `user`;

CREATE TABLE `user` (
  `id` BIGINT UNSIGNED NOT NULL PRIMARY KEY AUTO_INCREMENT,
  `user_id` VARCHAR(64) NOT NULL,
  `username` VARCHAR(32) NULL,
  `password` VARCHAR(255) NULL,
  `nickname` VARCHAR(32) NOT NULL,
  `phone` VARCHAR(15) NULL,
  `description` VARCHAR(255) NULL,
  `avatar_id` VARCHAR(64) NULL,
  `create_time` BIGINT NOT NULL,
  `version` BIGINT UNSIGNED NOT NULL)
 ENGINE=InnoDB;

CREATE UNIQUE INDEX `user_id_i`
  ON `user` (`user_id`);

CREATE UNIQUE INDEX `username_i`
  ON `user` (`username`);

CREATE UNIQUE INDEX `phone_i`
  ON `user` (`phone`);


-- user_index_backlog ------------------------------------------------------------

DROP TABLE IF EXISTS `user_index_backlog`;

CREATE TABLE `user_index_backlog` (
  `user_id` VARCHAR(64) NOT NULL PRIMARY KEY,
  `failed_at` BIGINT NOT NULL,
  `attempts` INT UNSIGNED NOT NULL,
  `last_error` VARCHAR(255) NOT NULL)
 ENGINE=InnoDB;


-- relation ------------------------------------------------------------

DROP TABLE IF EXISTS `relation`;

CREATE TABLE `relation` (
  `id` BIGINT UNSIGNED NOT NULL PRIMARY KEY AUTO_INCREMENT,
  `user_id` VARCHAR(64) NOT NULL,
  `peer_id` VARCHAR(64) NOT NULL,
  `create_time` BIGINT NOT NULL)
 ENGINE=InnoDB;

CREATE UNIQUE INDEX `relation_pair_i`
  ON `relation` (
    `user_id`,
    `peer_id`);

CREATE INDEX `relation_user_time_i`
  ON `relation` (
    `user_id`,
    `create_time`);


-- friend_apply ------------------------------------------------------------

DROP TABLE IF EXISTS `friend_apply`;

CREATE TABLE `friend_apply` (
  `id` BIGINT UNSIGNED NOT NULL PRIMARY KEY AUTO_INCREMENT,
  `event_id` VARCHAR(64) NOT NULL,
  `user_id` VARCHAR(64) NOT NULL,
  `peer_id` VARCHAR(64) NOT NULL,
  `status` TINYINT NOT NULL,
  `create_time` BIGINT NOT NULL,
  `update_time` BIGINT NOT NULL,
  `version` BIGINT UNSIGNED NOT NULL)
 ENGINE=InnoDB;

CREATE UNIQUE INDEX `event_id_i`
  ON `friend_apply` (`event_id`);

CREATE UNIQUE INDEX `apply_pair_i`
  ON `friend_apply` (
    `user_id`,
    `peer_id`);

CREATE INDEX `apply_inbox_i`
  ON `friend_apply` (
    `peer_id`,
    `status`,
    `create_time`);


-- chat_session ------------------------------------------------------------

DROP TABLE IF EXISTS `chat_session`;

CREATE TABLE `chat_session` (
  `id` BIGINT UNSIGNED NOT NULL PRIMARY KEY AUTO_INCREMENT,
  `session_id` VARCHAR(64) NOT NULL,
  `name` VARCHAR(64) NULL,
  `kind` TINYINT NOT NULL,
  `pair_key` VARCHAR(129) NULL,
  `creator_id` VARCHAR(64) NULL,
  `create_time` BIGINT NOT NULL)
 ENGINE=InnoDB;

CREATE UNIQUE INDEX `session_id_i`
  ON `chat_session` (`session_id`);

CREATE UNIQUE INDEX `pair_key_i`
  ON `chat_session` (`pair_key`);


-- chat_session_member ------------------------------------------------------------

DROP TABLE IF EXISTS `chat_session_member`;

CREATE TABLE `chat_session_member` (
  `id` BIGINT UNSIGNED NOT NULL PRIMARY KEY AUTO_INCREMENT,
  `session_id` VARCHAR(64) NOT NULL,
  `user_id` VARCHAR(64) NOT NULL)
 ENGINE=InnoDB;

CREATE UNIQUE INDEX `session_user_i`
  ON `chat_session_member` (
    `session_id`,
    `user_id`);

CREATE INDEX `member_user_i`
  ON `chat_session_member` (
    `user_id`,
    `session_id`);


-- message ------------------------------------------------------------

DROP TABLE IF EXISTS `message`;

CREATE TABLE `message` (
  `id` BIGINT UNSIGNED NOT NULL PRIMARY KEY AUTO_INCREMENT,
  `message_id` VARCHAR(64) NOT NULL,
  `session_id` VARCHAR(64) NOT NULL,
  `user_id` VARCHAR(64) NOT NULL,
  `message_type` TINYINT UNSIGNED NOT NULL,
  `create_time` BIGINT NOT NULL,
  `content` TEXT NULL,
  `file_id` VARCHAR(64) NULL,
  `file_name` VARCHAR(128) NULL,
  `file_size` BIGINT NULL)
 ENGINE=InnoDB;

CREATE UNIQUE INDEX `message_id_i`
  ON `message` (`message_id`);

CREATE INDEX `session_time_id_i`
  ON `message` (
    `session_id`,
    `create_time`,
    `message_id`);


-- index_backlog ------------------------------------------------------------

DROP TABLE IF EXISTS `index_backlog`;

CREATE TABLE `index_backlog` (
  `message_id` VARCHAR(64) NOT NULL PRIMARY KEY,
  `failed_at` BIGINT NOT NULL,
  `attempts` INT UNSIGNED NOT NULL,
  `last_error` VARCHAR(255) NOT NULL)
 ENGINE=InnoDB;

