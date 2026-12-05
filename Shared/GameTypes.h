#pragma once

enum class TileType
{
    Empty = 0,
    Grass,
    Water,
    Tree,
    Rock,
    Path,
    Wall,
    Portal,
    DungeonEntrance
};

enum class Direction
{
    Up = 0,
    Down,
    Left,
    Right
};

enum class CharacterClass
{
    Warrior = 0,
    Mage,
    Archer,
    Assassin
};

enum class MonsterType
{
    Slime = 0,
    Goblin,
    Skeleton,
    Orc,
    Demon,
    Dragon,
    Boss
};

enum class ItemType
{
    Weapon,
    Armor,
    Helmet,
    Shield,
    Potion,
    Scroll,
    Material
};

enum class ItemRarity
{
    Common = 0,
    Uncommon,
    Rare,
    Epic,
    Legendary
};

enum class SkillType
{
    Attack,
    Heal,
    Buff,
    Debuff,
    Ultimate
};

enum class ChatChannel
{
    Normal,
    Guild,
    Party,
    Whisper,
    System
};

enum class GuildRank
{
    Member = 0,
    Officer,
    ViceMaster,
    Master
};

enum class DungeonType
{
    Normal = 0,
    Hard,
    Hell,
    BossRush
};
