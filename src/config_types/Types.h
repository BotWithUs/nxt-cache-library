#pragma once

#include "config_types/ScriptVarType.h"
#include "core/RSBuffer.h"

#include <array>
#include <cstdint>
#include <map>
#include <optional>
#include <string>
#include <utility>
#include <variant>
#include <vector>

class VarbitType
{
public:
    int id;
    // Opcode 1's var id, a big smart as the client reads it: 2 bytes below 0x8000 (with
    // 0x7FFF decoding to -1), else 4 bytes masked to 31 bits.
    int varId{};
    int domainType{};
    int msb{};
    int lsb{};
    // Opcode 16, a payload-less flag. Its meaning is not established; on the 951 cache it
    // closes 186 records (ids 59651-61852), always right before the terminator.
    bool hasOp16{};
    // Opcode 17, a payload-less flag the client reads; its meaning is not established.
    bool hasOp17{};

    // The first opcode decode() did not recognise and stopped at, or -1.
    int unknownOpcode{-1};

    explicit VarbitType() : id(-1) {}

    void decode(RSBuffer &buffer);
};

class NpcType
{
public:
    int id;
    std::string name;
    std::vector<std::string> options;
    std::vector<int> quests;
    std::vector<int> transforms;
    std::map<int, std::variant<int, std::string>> params;
    int combatLevel{};
    int varbitId{-1};
    int varpId{-1};
    // Opcode 111, a payload-less flag. Its meaning is not established; the name is a guess
    // kept for compatibility.
    bool animateIdle = true;

    // Every default below is the value the client uses when the opcode is absent; -1 is
    // "none" unless noted.
    bool isOnMiniMap = true;
    bool isActive = true;
    bool walkSmoothing = true;
    bool isAlwaysOnTop{};
    bool isAlwaysOnBottom{};
    bool isFamiliar{};
    bool attackOpHasPriority = true;
    bool castsShadows = true;
    int gridSize{1};
    // maxRange is never below wanderRange, and is wanderRange + 2 when the record does not
    // carry it.
    int wanderRange{5};
    int maxRange{7};
    int turnSpeed{32};
    // 128 is a scale of 1.0.
    int resizeX{128};
    int resizeY{128};
    int resizeZ{128};
    int overlayHeight{-1};
    int basId{-1};
    int mapElementId{-1};
    // An integer, not a flag: 0 and -1 (absent) are different values.
    int roughBounding{-1};
    // Signed; 0 when absent.
    int priorityOffset{};
    // Index-aligned with options; the sixth belongs to the client's own Examine option.
    int cursors[6]{-1, -1, -1, -1, -1, -1};
    int backgroundSoundReady{-1};
    int backgroundSoundCrawl{-1};
    int backgroundSoundWalk{-1};
    int backgroundSoundRun{-1};
    int backgroundSoundRange{};
    int backgroundSoundDropoffRange{};
    int backgroundSoundVolume{255};
    // An axis-aligned box as {x, y, z} corners.
    struct Bounds
    {
        std::array<int, 3> min{};
        std::array<int, 3> max{};
    };
    std::optional<Bounds> customBounding;

    // The first opcode decode() did not recognise and stopped at, or -1.
    int unknownOpcode{-1};

    explicit NpcType() : id(-1), options(5) {}

    void decode(RSBuffer &buffer);

private:
    static constexpr int kNone16 = 0xFFFF;
    static constexpr int kNone24 = 0xFFFFFF;

    // Each returns false, reading nothing, when the opcode is not one of its own.
    bool decodeFlag(unsigned char opcode);
    bool decodeStaticField(RSBuffer &buffer, unsigned char opcode);

    void decodeBackgroundSounds(RSBuffer &buffer);
    void decodeCustomBounding(RSBuffer &buffer);
    void decodeTransforms(RSBuffer &buffer, unsigned char opcode);
};

class LocationType
{
public:
    int id;
    std::string name{};
    std::vector<int> transforms{};
    std::vector<int> animations{};
    std::vector<std::string> options{};
    std::map<int, std::variant<int, std::string>> params{};
    int varbitId{-1};
    int varpId{-1};
    int sizeX{};
    int sizeY{};
    int interactType{};
    int solidType{2};
    int scaleX{};
    int scaleY{};
    int scaleZ{};
    int mapSpriteId{};
    int mapAreaId{-1};
    int cursors[6]{-1, -1, -1, -1, -1, -1};
    bool isMembers{};
    // The record carries interactType (opcode 19). Without it interactType reads 0 too,
    // but that 0 is only a default: a loc with an option and no opcode 19 is clickable.
    bool hasInteractType{};
    // The first opcode decode() did not recognise and stopped at, or -1.
    int unknownOpcode{-1};

    explicit LocationType() : id(-1), options(5) {}

    void decode(RSBuffer &buffer);

private:
    static constexpr int kNone16 = 0xFFFF;
    static constexpr int kNone24 = 0xFFFFFF;

    void decodeTransforms(RSBuffer &buffer, unsigned char opcode);
};

class ItemType
{
public:
    int id;

    int modelID{};
    std::vector<int> modelIds;
    int modelZoom{2000};
    int modelRotationX{};
    int modelRotationY{};
    int modelOffsetX{};
    int modelOffsetY{};
    int modelAngleZ{};
    int resizeX{};
    int resizeY{};
    int resizeZ{};
    int8_t ambient{};
    int contrast{};

    std::string name;
    std::string effect;
    int64_t shopPrice{1};
    int geBuyLimit{};
    int category{};
    uint8_t searchable{};

    bool isStackable{};
    int multistackSize{};
    int notedID{-1};
    int templateID{-1};
    bool neverStackable{};

    int8_t wearpos{-1};
    int8_t wearpos2{-1};
    int8_t wearpos3{-1};
    int maleModel1{-1};
    int maleModel2{-1};
    int maleModel3{-1};
    int femaleModel1{-1};
    int femaleModel2{-1};
    int femaleModel3{-1};
    int maleHeadModel1{-1};
    int maleHeadModel2{-1};
    int femaleHeadModel1{-1};
    int femaleHeadModel2{-1};
    int maleModelOffsetX{};
    int maleModelOffsetY{};
    int maleModelOffsetZ{};
    int femaleModelOffsetX{};
    int femaleModelOffsetY{};
    int femaleModelOffsetZ{};

    std::vector<uint16_t> originalColors;
    std::vector<uint16_t> replacementColors;
    std::vector<uint16_t> originalTextures;
    std::vector<uint16_t> replacementTextures;
    std::vector<int8_t> recolorPalette;

    bool op15Bool{};
    bool isMembers{};
    bool isAllowedOnGE{};
    bool randomizeGroundPos{};

    int8_t teamId{};
    int lentItemId{-1};
    int lendTemplate{-1};

    int bindId{-1};
    int boundTemplate{-1};

    int shardItemId{-1};
    int shardTemplateId{-1};
    uint16_t shardCombineAmount{};
    std::string shardName;

    int groundCursors[6]{-1, -1, -1, -1, -1, -1};
    int inventoryCursors[5]{-1, -1, -1, -1, -1};

    int pickSizeShift{};

    // 24-bit id that arrived with the extended-id opcodes. Observed only on the
    // 55 "Furniture plans: ..." items, all pointing at item 61878 -- a nameless
    // stackable item identical in shape to the noted template (799) but
    // recoloured, so this reads as a template id in the noted-template family.
    // Left under its opcode name until the role is confirmed.
    int op182Value{-1};

    std::vector<std::string> componentOptions;
    std::vector<std::string> groundOptions;
    std::vector<std::pair<int, int>> stackIDs;
    std::vector<int> quests;
    std::map<int, std::variant<int, std::string>> params;

    // The first opcode decode() did not recognise and stopped at, or -1.
    int unknownOpcode{-1};

    explicit ItemType() : id(-1), componentOptions(5), groundOptions(5), stackIDs(10) {}

    void decode(RSBuffer &buffer);
};

class ParamType
{
public:
    int32_t id;
    ScriptVarType *type;
    std::string defaultString;
    bool autoDisable = true;
    int32_t defaultInt{};

    // The first opcode decode() did not recognise and stopped at, or -1.
    int unknownOpcode{-1};

    explicit ParamType() : id(-1), type(nullptr) {}

    void decode(RSBuffer &buffer);
};

class InventoryType
{
public:
    int id;
    int capacity;
    std::vector<int> stackIds{};
    std::vector<int> stackAmounts{};
    // Opcode 24, a payload-less flag. Its meaning is not established; on the 951 cache it
    // closes 9 records, always right after opcode 2 and before the terminator.
    bool hasOp24{};

    // The first opcode decode() did not recognise and stopped at, or -1.
    int unknownOpcode{-1};

    explicit InventoryType() : id(-1), capacity(0) {}

    void decode(RSBuffer &buffer);
};

class EnumType
{
public:
    int id;
    int inputTypeId{-1};
    int outputTypeId{-1};
    int intDefault{};
    std::string stringDefault;
    int entryCount{};
    std::map<int, std::variant<int, std::string>> entries;

    // The first opcode decode() did not recognise and stopped at, or -1.
    int unknownOpcode{-1};

    explicit EnumType() : id(-1) {}

    void decode(RSBuffer &buffer);
};

class StructType
{
public:
    int id;
    std::map<int, std::variant<int, std::string>> params;

    // The first opcode decode() did not recognise and stopped at, or -1.
    int unknownOpcode{-1};

    explicit StructType() : id(-1) {}

    void decode(RSBuffer &buffer);
};

class SequenceType
{
public:
    int id;
    std::vector<int> frameLengths;
    std::vector<int> frames;
    std::vector<int> secondaryFrames;
    int loopOffset{-1};
    int priority{};
    int offHand{-1};
    int mainHand{-1};
    int maxLoops{};
    int animatingPrecedence{};
    int walkingPrecedence{};
    int replayMode{};
    bool tweened{};
    int newFramesId{-1};
    // Opcode 27: one signed byte, as the client reads it, or empty when absent. Its
    // meaning is not established; on the 951 cache every carrier holds -2 or -1.
    std::optional<int> op27;
    // Opcode 3: a smart count, then that many smarts. The client reads and discards them,
    // so they are kept under the opcode number only.
    std::vector<int> op3;
    // Opcode 17, a payload-less flag the client reads; its meaning is not established.
    bool hasOp17{};
    std::map<int, std::variant<int, std::string>> params;

    // The first opcode decode() did not recognise and stopped at, or -1.
    int unknownOpcode{-1};

    explicit SequenceType() : id(-1) {}

    void decode(RSBuffer &buffer);
};

class QuestType
{
public:
    int id;
    // Opcodes 1 and 2 are optional strings: a flag byte, then a string only when the flag
    // is 0. A non-zero flag leaves the field empty and carries no string.
    std::string name;
    std::string listName;
    int parentQuestId{-1};
    int category{};
    int difficulty{};
    bool membersOnly{};
    int questPoints{};
    int questPointReq{};
    // Opcode 17, a big smart: 0x7FFF decodes to -1, like the default.
    int questItemSprite{-1};
    int alternateStartLocation{};
    std::vector<int> startLocations;
    std::vector<int> dependentQuestIds;
    std::vector<std::pair<int, int>> skillRequirements;
    // {var id, start value, end value}. progressVarbits holds both opcode 4 (16-bit
    // varbit id) and opcode 22 (24-bit varbit id), which is the form the 951 cache uses.
    std::vector<std::array<int, 3>> progressVarps;
    std::vector<std::array<int, 3>> progressVarbits;
    // Opcodes 18 (varp) and 19 (varbit): a var that must hold a value in [min, max].
    struct VarRequirement
    {
        int id{};
        int min{};
        int max{};
        std::string description;
    };
    std::vector<VarRequirement> varpRequirements;
    std::vector<VarRequirement> varbitRequirements;
    std::map<int, std::variant<int, std::string>> params;
    // The first opcode decode() did not recognise and stopped at, or -1.
    int unknownOpcode{-1};

    explicit QuestType() : id(-1) {}

    void decode(RSBuffer &buffer);
};

class UnderlayType
{
public:
    int id;
    int color{0};
    int texture{-1};

    // The first opcode decode() did not recognise and stopped at, or -1.
    int unknownOpcode{-1};

    explicit UnderlayType() : id(-1) {}

    void decode(RSBuffer &buffer);
};

class OverlayType
{
public:
    int id;
    int color{0};
    int secondaryColor{-1};
    int texture{-1};
    bool visible{true};
    bool isWater{false};

    // The first opcode decode() did not recognise and stopped at, or -1.
    int unknownOpcode{-1};

    explicit OverlayType() : id(-1) {}

    void decode(RSBuffer &buffer);
};

class WorldMapElementType
{
public:
    int id;
    int spriteId{-1};
    int spriteId2{-1};
    std::string name;
    int configRef{-1};
    int category{0};
    std::vector<std::string> options;
    std::vector<std::pair<int16_t, int16_t>> coordinates;
    std::vector<int> regionIds;
    std::string tooltip;
    int elementId{-1};
    int coord1{0};
    int coord2{0};
    int varbitId{-1};
    int varpId{-1};
    int conditionMin{-1};
    int conditionMax{-1};
    std::map<int, std::variant<int, std::string>> params;

    // Opcodes 250 and 251: a 24-bit varbit id, a 16-bit varp id (exactly one is set, the
    // other is its all-ones "none" and decodes to -1), then g4 min and g4 max. They have
    // the shape of opcodes 9 and 20 with a wider varbit id, and on the 951 cache 9 and 20
    // no longer occur, but which is which is not established, so they stay separate.
    struct VarCondition
    {
        int varbitId{-1};
        int varpId{-1};
        int min{};
        int max{};
    };
    std::optional<VarCondition> op250;
    std::optional<VarCondition> op251;

    // Opcode 252: a 24-bit varbit id, a 16-bit varp id, a count byte, then count + 1 u16
    // world map element ids (0xFFFF decodes to -1) -- opcode 26 with a wider varbit id.
    // Opcode 253 is the same with a u16 default element id after the varp id -- opcode 27
    // with a wider varbit id. defaultElementId stays -1 for 252, which has none.
    struct VarSwitch
    {
        int varbitId{-1};
        int varpId{-1};
        int defaultElementId{-1};
        std::vector<int> elementIds;
    };
    std::optional<VarSwitch> op252;
    std::optional<VarSwitch> op253;

    // The first opcode decode() did not recognise and stopped at, or -1.
    int unknownOpcode{-1};

    explicit WorldMapElementType() : id(-1), options(5) {}

    void decode(RSBuffer &buffer);
};

using DbCellValue = std::variant<int, int64_t, std::string>;

struct DbRowData
{
    std::vector<int> columnTypeIds;
    std::vector<DbCellValue> values;
};

class DbRowType
{
public:
    int id;
    int tableId = -1;
    std::map<int, DbRowData> rows;

    // The first opcode decode() did not recognise and stopped at, or -1.
    int unknownOpcode{-1};

    explicit DbRowType() : id(-1) {}

    void decode(RSBuffer &buffer);

    [[nodiscard]] bool hasColumnType(int scriptVarTypeId) const;
    [[nodiscard]] std::vector<int> getIntValuesForColumnType(int scriptVarTypeId) const;

    [[nodiscard]] int getCol0IntKey() const;
    [[nodiscard]] const DbRowData *getRow(int rowIndex) const;
};
