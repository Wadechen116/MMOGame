#pragma once
#include <cstdint>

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
    Mage = 1,
    Archer = 2,
    Assassin = 3,
    Sniper = 4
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
    Weapon = 0,
    Armor = 1, // Chest; legacy value is retained.
    Helmet = 2,
    Shield = 3,
    Potion = 4,
    Scroll = 5,
    Material = 6,
    Gloves = 7,
    Legs = 8,
    Boots = 9,
    Belt = 10,
    Necklace = 11,
    Earring = 12,
    Bracelet = 13,
    Ring = 14,
    Wings = 15,
    MountItem = 16,
    Gem = 17,
    DrillTool = 18,
    EnhanceStone = 19,
    ProtectionCharm = 20
};

// Town item metadata. Appending these types does not admit new packets or
// reinterpret legacy equipment slots; TownItemRules owns that explicit map.
enum class WeaponClass : std::uint8_t
{
    None = 0, OneHandSword = 1, TwoHandSword = 2, Shield = 3,
    OneHandStaff = 4, TwoHandStaff = 5, OneHandBow = 6,
    TwoHandCrossbow = 7, SingleGun = 8, DualGuns = 9,
    DualBlades = 10, Claws = 11, TwoHandAxe = 12, Dagger = 13
};

enum class EquipSlotId : std::uint8_t
{
    MainHand = 0, OffHand = 1, Helmet = 2, Chest = 3, Gloves = 4,
    Legs = 5, Boots = 6, Belt = 7, Necklace = 8,
    EarringLeft = 9, EarringRight = 10,
    BraceletLeft = 11, BraceletRight = 12,
    RingLeft = 13, RingRight = 14, Wings = 15, Mount = 16,
    Invalid = 255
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
