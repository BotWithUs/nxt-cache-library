#include "config_types/Types.h"

#include <algorithm>
#include <optional>
#include <tuple>
#include <utility>

namespace
{

// Opcode 204 entry: g2, g1, then two triples of g4.
constexpr int kOp204EntryBytes = 27;
// Opcode 206 entry: g1, g4, g4, g4, g1, g4, g3, g2, g2, g4, g4, g4.
constexpr int kOp206EntryBytes = 37;

void skipOverrideGroups(RSBuffer &buffer, bool hasExtra)
{
    int groups = buffer.readUnsignedByte();
    for (int g = 0; g < groups; g++)
    {
        buffer.skip(1);
        int entries = buffer.readUnsignedByte();
        for (int e = 0; e < entries; e++)
        {
            buffer.skip(4);
            buffer.readSmartInt();
            if (hasExtra)
            {
                buffer.skip(std::min(static_cast<int>(buffer.readUnsignedByte()), 3));
            }
        }
    }
}

// The var override block of npc opcodes 186/189 and loc opcodes 205/209; 189 and 209
// carry a 24-bit leading id. None of it is exposed, the walk only keeps the stream
// aligned.
void skipOverrideBlock(RSBuffer &buffer, bool isExtendedId)
{
    buffer.skip(2);
    buffer.skip(isExtendedId ? 3 : 2);
    buffer.skip(2);
    const int flags = buffer.readUnsignedByte();
    if ((flags & 0x1) != 0)
    {
        skipOverrideGroups(buffer, true);
    }
    if ((flags & 0x2) != 0)
    {
        skipOverrideGroups(buffer, false);
    }
    for (int mask = 0x4; mask <= 0x8; mask <<= 1)
    {
        if ((flags & mask) == 0)
        {
            continue;
        }
        int groups = buffer.readUnsignedByte();
        for (int g = 0; g < groups; g++)
        {
            buffer.skip(1);
            buffer.skip(buffer.readUnsignedByte() * 8);
        }
    }
    if ((flags & 0x10) != 0)
    {
        buffer.skip(buffer.readUnsignedByte() * 8);
    }
    buffer.skip(2);
}

// Quest opcodes 3, 4 and 22: a count, then {var id, start, end}. Opcode 22 is the
// varbit form with a 24-bit id; 3 (varp) and 4 (varbit) carry a 16-bit id.
void readQuestProgressVars(RSBuffer &buffer, bool isWideId, std::vector<std::array<int, 3>> &outVars)
{
    const int count = buffer.readUnsignedByte();
    for (int i = 0; i < count; i++)
    {
        const int varId = isWideId ? buffer.readMediumInt() : buffer.readUnsignedShort();
        const int start = buffer.readInt();
        const int end = buffer.readInt();
        outVars.push_back({varId, start, end});
    }
}

// Quest opcodes 18 and 19: a count, then {g4 var id, g4 min, g4 max, string}.
void readQuestVarRequirements(RSBuffer &buffer, std::vector<QuestType::VarRequirement> &outRequirements)
{
    const int count = buffer.readUnsignedByte();
    for (int i = 0; i < count; i++)
    {
        QuestType::VarRequirement requirement;
        requirement.id = buffer.readInt();
        requirement.min = buffer.readInt();
        requirement.max = buffer.readInt();
        requirement.description = buffer.readString();
        outRequirements.push_back(std::move(requirement));
    }
}

// Quest opcodes 1 and 2: a flag byte, then a string only when the flag is 0. A non-zero
// flag means "no string" and is followed by nothing.
std::string readOptionalString(RSBuffer &buffer)
{
    if (buffer.readUnsignedByte() != 0)
    {
        return {};
    }
    return buffer.readString();
}

// A u16 world map element id, with its all-ones "none" decoded to -1.
int readWorldMapElementId(RSBuffer &buffer)
{
    constexpr int kNoElement = 0xFFFF;
    const int elementId = buffer.readUnsignedShort();
    return elementId == kNoElement ? -1 : elementId;
}

// The 24-bit varbit id, 16-bit varp id pair that leads world map opcodes 250-253, with
// each all-ones "none" decoded to -1.
std::pair<int, int> readWorldMapVarPair(RSBuffer &buffer)
{
    constexpr int kNoVarbit = 0xFFFFFF;
    constexpr int kNoVarp = 0xFFFF;
    const int varbitId = buffer.readMediumInt();
    const int varpId = buffer.readUnsignedShort();
    return {varbitId == kNoVarbit ? -1 : varbitId, varpId == kNoVarp ? -1 : varpId};
}

WorldMapElementType::VarCondition readWorldMapVarCondition(RSBuffer &buffer)
{
    WorldMapElementType::VarCondition condition;
    std::tie(condition.varbitId, condition.varpId) = readWorldMapVarPair(buffer);
    condition.min = buffer.readInt();
    condition.max = buffer.readInt();
    return condition;
}

// World map opcodes 252 and 253: the var pair, for 253 a default element id, then a
// count byte and count + 1 element ids. The client takes any count.
WorldMapElementType::VarSwitch readWorldMapVarSwitch(RSBuffer &buffer, bool hasDefault)
{
    WorldMapElementType::VarSwitch varSwitch;
    std::tie(varSwitch.varbitId, varSwitch.varpId) = readWorldMapVarPair(buffer);
    if (hasDefault)
    {
        varSwitch.defaultElementId = readWorldMapElementId(buffer);
    }
    const int count = buffer.readUnsignedByte();
    for (int i = 0; i <= count; i++)
    {
        varSwitch.elementIds.push_back(readWorldMapElementId(buffer));
    }
    return varSwitch;
}

} // namespace

void VarbitType::decode(RSBuffer &buffer)
{
    while (true)
    {
        unsigned char opcode = buffer.readUnsignedByte();
        if (opcode == 0)
        {
            break;
        }
        if (opcode == 1)
        {
            domainType = buffer.readUnsignedByte();
            varId = buffer.readBigSmart();
        }
        else if (opcode == 2)
        {
            lsb = buffer.readUnsignedByte();
            msb = buffer.readUnsignedByte();
        }
        else if (opcode == 16)
        {
            hasOp16 = true;
        }
        else if (opcode == 17)
        {
            hasOp17 = true;
        }
        else
        {
            // An unknown opcode's payload width is unknown, so stop rather than read the
            // rest of the record out of alignment as further opcodes.
            unknownOpcode = opcode;
            break;
        }
    }
}

void NpcType::decode(RSBuffer &buffer)
{
    std::optional<int> rawMaxRange;
    while (buffer.remaining() > 0)
    {
        unsigned char opcode = buffer.readUnsignedByte();
        if (opcode == 0)
        {
            break;
        }
        if (decodeFlag(opcode) || decodeStaticField(buffer, opcode))
        {
            continue;
        }

        if (opcode == 1)
        {
            int count = buffer.readUnsignedByte();
            for (int i = 0; i < count; i++)
            {
                buffer.readSmartInt();
            }
        }
        else if (opcode == 2)
        {
            name = buffer.readString();
        }
        else if (opcode == 27)
        {
            rawMaxRange = buffer.readUnsignedShort();
        }
        else if (opcode >= 30 && opcode <= 34)
        {
            options[opcode - 30] = buffer.readString();
        }
        else if (opcode == 39)
        {
            buffer.skip(1);
        }
        else if (opcode == 40)
        {
            int count = buffer.readUnsignedByte();
            for (int i = 0; i < count; ++i)
            {
                buffer.skip(4);
            }
        }
        else if (opcode == 41)
        {
            int count = buffer.readUnsignedByte();
            for (int i = 0; i < count; ++i)
            {
                buffer.skip(4);
            }
        }
        else if (opcode == 42)
        {
            int count = buffer.readUnsignedByte();
            for (int i = 0; i < count; ++i)
            {
                buffer.skip(1);
            }
        }
        else if (opcode == 44 || opcode == 45 || opcode == 252)
        {
            buffer.skip(2);
        }
        else if (opcode == 60)
        {
            int count = buffer.readUnsignedByte();
            for (int i = 0; i < count; ++i)
            {
                buffer.readSmartInt();
            }
        }
        else if (opcode == 95)
        {
            combatLevel = buffer.readUnsignedShort();
        }
        else if (opcode == 100 || opcode == 101)
        {
            buffer.skip(1);
        }
        else if (opcode == 102)
        {
            int vv = buffer.readUnsignedByte();
            int t = 0;
            for (int i = vv; i != 0; i >>= 1)
            {
                t++;
            }
            for (int i = 0; i < t; i++)
            {
                if ((vv & 1 << i) != 0)
                {
                    buffer.readSmartInt();
                    buffer.readSmart();
                }
            }
        }
        else if (opcode == 106 || opcode == 118 || opcode == 187 || opcode == 188)
        {
            decodeTransforms(buffer, opcode);
        }
        else if (opcode == 111)
        {
            animateIdle = false;
        }
        else if (opcode == 113)
        {
            buffer.skip(4);
        }
        else if (opcode == 114)
        {
            buffer.skip(2);
        }
        else if (opcode == 119)
        {
            buffer.skip(1);
        }
        else if (opcode == 121)
        {
            int count = buffer.readUnsignedByte();
            for (int i = 0; i < count; ++i)
            {
                buffer.skip(4);
            }
        }
        else if (opcode == 125)
        {
            buffer.skip(1);
        }
        else if (opcode == 128)
        {
            buffer.skip(1);
        }
        else if (opcode == 138 || opcode == 139)
        {
            buffer.readSmartInt();
        }
        else if (opcode >= 150 && opcode <= 154)
        {
            options[opcode - 150] = buffer.readString();
        }
        else if (opcode == 155)
        {
            buffer.skip(4);
        }
        else if (opcode == 160)
        {
            int count = buffer.readUnsignedByte();
            quests.resize(count);
            for (int i = 0; i < count; ++i)
            {
                quests[i] = buffer.readUnsignedShort();
            }
        }
        else if (opcode == 162)
        {
            buffer.skip(0);
        }
        else if (opcode == 164)
        {
            buffer.skip(4);
        }
        else if (opcode == 165)
        {
            buffer.skip(1);
        }
        else if (opcode == 169)
        {
            buffer.skip(0);
        }
        else if (opcode == 182 || opcode == 183)
        {
            buffer.skip(0);
        }
        else if (opcode == 180)
        {
            buffer.skip(1);
        }
        else if (opcode == 181)
        {
            buffer.skip(3);
        }
        else if (opcode == 184)
        {
            buffer.skip(1);
        }
        else if (opcode == 185)
        {
            buffer.skip(0);
        }
        else if (opcode == 186 || opcode == 189)
        {
            skipOverrideBlock(buffer, opcode == 189);
        }
        else if (opcode == 249)
        {
            int count = buffer.readUnsignedByte();
            for (int i = 0; i < count; ++i)
            {
                bool isString = buffer.readUnsignedByte() == 1;
                int key = buffer.readMediumInt();
                if (isString)
                {
                    params[key] = buffer.readString();
                }
                else
                {
                    params[key] = buffer.readInt();
                }
            }
        }
        else
        {
            // The client has no fallback for an unknown opcode, and its payload width is
            // unknown, so stop rather than read the rest of the stream out of alignment.
            unknownOpcode = opcode;
            break;
        }
    }
    // Every break out of the loop ends here, so a record that stops early still has a
    // consistent range. A decode that throws does not get here.
    maxRange = std::max(rawMaxRange.value_or(wanderRange + 2), wanderRange);
}

bool NpcType::decodeFlag(unsigned char opcode)
{
    switch (opcode)
    {
        case 93:
            isOnMiniMap = false;
            return true;
        case 99:
            isAlwaysOnTop = true;
            return true;
        case 107:
            isActive = false;
            return true;
        case 109:
            walkSmoothing = false;
            return true;
        case 141:
            isFamiliar = true;
            return true;
        case 143:
            isAlwaysOnBottom = true;
            return true;
        case 158:
            attackOpHasPriority = true;
            return true;
        case 159:
            attackOpHasPriority = false;
            return true;
        case 178:
            castsShadows = false;
            return true;
        default:
            return false;
    }
}

bool NpcType::decodeStaticField(RSBuffer &buffer, unsigned char opcode)
{
    switch (opcode)
    {
        case 12:
            gridSize = buffer.readUnsignedByte();
            return true;
        case 26:
            wanderRange = buffer.readUnsignedShort();
            return true;
        case 97:
            resizeX = buffer.readUnsignedShort();
            resizeZ = resizeX;
            return true;
        case 98:
            resizeY = buffer.readUnsignedShort();
            return true;
        case 103:
            turnSpeed = buffer.readUnsignedShort();
            return true;
        case 123:
            overlayHeight = buffer.readUnsignedShort();
            return true;
        case 127:
            basId = buffer.readUnsignedShort();
            return true;
        case 134:
            decodeBackgroundSounds(buffer);
            return true;
        case 137:
            // Writes the same slot as opcode 171; whichever comes last wins.
            cursors[1] = buffer.readUnsignedShort();
            return true;
        case 140:
            backgroundSoundVolume = buffer.readUnsignedByte();
            return true;
        case 142:
            mapElementId = buffer.readUnsignedShort();
            return true;
        case 163:
            roughBounding = buffer.readUnsignedByte();
            return true;
        case 168:
            backgroundSoundDropoffRange = buffer.readUnsignedByte();
            return true;
        case 170:
        case 171:
        case 172:
        case 173:
        case 174:
        case 175:
            cursors[opcode - 170] = buffer.readUnsignedShort();
            return true;
        case 179:
            decodeCustomBounding(buffer);
            return true;
        case 253:
            priorityOffset = static_cast<int8_t>(buffer.readUnsignedByte());
            return true;
        default:
            return false;
    }
}

void NpcType::decodeBackgroundSounds(RSBuffer &buffer)
{
    for (int *soundId : {&backgroundSoundReady, &backgroundSoundCrawl, &backgroundSoundWalk, &backgroundSoundRun})
    {
        const int raw = buffer.readUnsignedShort();
        *soundId = raw == kNone16 ? -1 : raw;
    }
    backgroundSoundRange = buffer.readUnsignedByte();
}

void NpcType::decodeCustomBounding(RSBuffer &buffer)
{
    std::array<int, 6> raw{};
    for (int &value : raw)
    {
        value = buffer.readSignedSmart();
    }
    // The record's Y axis points the other way, so negating it also swaps which of the
    // two Y values is the lower corner.
    customBounding = Bounds{{raw[0], -raw[4], raw[2]}, {raw[3], -raw[1], raw[5]}};
}

void NpcType::decodeTransforms(RSBuffer &buffer, unsigned char opcode)
{
    // 187 and 188 are 106 and 118 with a 24-bit varbit id; 118 and 188 add a default id.
    const bool isExtendedVarbit = opcode == 187 || opcode == 188;
    const bool hasDefault = opcode == 118 || opcode == 188;
    if (isExtendedVarbit)
    {
        varbitId = buffer.readMediumInt();
        varbitId = varbitId == kNone24 ? -1 : varbitId;
    }
    else
    {
        varbitId = buffer.readUnsignedShort();
        varbitId = varbitId == kNone16 ? -1 : varbitId;
    }
    varpId = buffer.readUnsignedShort();
    varpId = varpId == kNone16 ? -1 : varpId;
    int defaultId = -1;
    if (hasDefault)
    {
        defaultId = buffer.readUnsignedShort();
        defaultId = defaultId == kNone16 ? -1 : defaultId;
    }
    int size = buffer.readSmart();
    transforms.resize(size + 2);
    for (int i = 0; i <= size; i++)
    {
        transforms[i] = buffer.readUnsignedShort();
        if (transforms[i] == kNone16)
        {
            transforms[i] = -1;
        }
    }
    transforms[size + 1] = defaultId;
}

void LocationType::decode(RSBuffer &buffer)
{
    while (buffer.remaining() > 0)
    {
        unsigned char opcode = buffer.readUnsignedByte();
        if (opcode == 0)
        {
            break;
        }
        else if (opcode == 1)
        {
            int count = buffer.readUnsignedByte();
            for (int i = 0; i < count; i++)
            {
                buffer.skip(1);
                int count1 = buffer.readUnsignedByte();
                for (int j = 0; j < count1; j++)
                {
                    buffer.readSmartInt();
                }
            }
        }
        else if (opcode == 2)
        {
            name = buffer.readString();
        }
        else if (opcode == 14)
        {
            sizeX = buffer.readUnsignedByte();
        }
        else if (opcode == 15)
        {
            sizeY = buffer.readUnsignedByte();
        }
        else if (opcode == 17)
        {
            solidType = 0;
        }
        else if (opcode == 18)
        {
            buffer.skip(0);
        }
        else if (opcode == 19)
        {
            interactType = buffer.readUnsignedByte();
            hasInteractType = true;
        }
        else if (opcode == 21 || opcode == 22 || opcode == 23)
        {
            buffer.skip(0);
        }
        else if (opcode == 24)
        {
            animations.push_back(buffer.readSmartInt());
        }
        else if (opcode == 27)
        {
            solidType = 1;
        }
        else if (opcode == 28)
        {
            buffer.skip(1);
        }
        else if (opcode == 29)
        {
            buffer.skip(1);
        }
        else if (opcode == 39)
        {
            buffer.skip(1);
        }
        else if (opcode >= 30 && opcode <= 34)
        {
            options[opcode - 30] = buffer.readString();
        }
        else if (opcode == 40)
        {
            int count = buffer.readUnsignedByte();
            for (int i = 0; i < count; ++i)
            {
                buffer.skip(4);
            }
        }
        else if (opcode == 41)
        {
            int count = buffer.readUnsignedByte();
            for (int i = 0; i < count; ++i)
            {
                buffer.skip(4);
            }
        }
        else if (opcode == 42)
        {
            int count = buffer.readUnsignedByte();
            for (int i = 0; i < count; ++i)
            {
                buffer.skip(1);
            }
        }
        else if (opcode == 44 || opcode == 45)
        {
            buffer.skip(2);
        }
        else if (opcode == 62 || opcode == 64)
        {
            buffer.skip(0);
        }
        else if (opcode == 65)
        {
            scaleX = buffer.readUnsignedShort();
        }
        else if (opcode == 66)
        {
            scaleY = buffer.readUnsignedShort();
        }
        else if (opcode == 67)
        {
            scaleZ = buffer.readUnsignedShort();
        }
        else if (opcode == 69)
        {
            buffer.skip(1);
        }
        else if (opcode == 70 || opcode == 71 || opcode == 72)
        {
            buffer.skip(2);
        }
        else if (opcode == 73 || opcode == 74)
        {
            buffer.skip(0);
        }
        else if (opcode == 75)
        {
            buffer.skip(1);
        }
        else if (opcode == 77 || opcode == 92 || opcode == 207 || opcode == 208)
        {
            decodeTransforms(buffer, opcode);
        }
        else if (opcode == 78)
        {
            buffer.skip(3);
        }
        else if (opcode == 79)
        {
            buffer.skip(5);
            int count = buffer.readUnsignedByte();
            for (int i = 0; i < count; ++i)
            {
                buffer.skip(2);
            }
        }
        else if (opcode == 81)
        {
            buffer.skip(1);
        }
        else if (opcode == 82 || opcode == 88 || opcode == 89)
        {
            buffer.skip(0);
        }
        else if (opcode == 91)
        {
            isMembers = true;
        }
        else if (opcode == 93 || opcode == 95)
        {
            buffer.skip(2);
        }
        else if (opcode == 94 || opcode == 97 || opcode == 98)
        {
            buffer.skip(0);
        }
        else if (opcode == 101)
        {
            buffer.skip(1);
        }
        else if (opcode == 102)
        {
            mapSpriteId = buffer.readUnsignedShort();
        }
        else if (opcode == 103 || opcode == 105)
        {
            buffer.skip(0);
        }
        else if (opcode == 104)
        {
            buffer.skip(1);
        }
        else if (opcode == 106)
        {
            int count = buffer.readUnsignedByte();
            for (int i = 0; i < count; ++i)
            {
                animations.push_back(buffer.readSmartInt());
                buffer.skip(1);
            }
        }
        else if (opcode == 107)
        {
            mapAreaId = buffer.readUnsignedShort();
        }
        else if (opcode >= 108 && opcode <= 111)
        {
            buffer.skip(0);
        }
        else if (opcode >= 150 && opcode < 155)
        {
            options[opcode - 150] = buffer.readString();
        }
        else if (opcode == 160)
        {
            int count = buffer.readUnsignedByte();
            for (int i = 0; i < count; ++i)
            {
                buffer.skip(2);
            }
        }
        else if (opcode == 162 || opcode == 163)
        {
            buffer.skip(4);
        }
        else if (opcode >= 164 && opcode <= 167)
        {
            buffer.skip(2);
        }
        else if (opcode == 170 || opcode == 171)
        {
            buffer.readSmart();
        }
        else if (opcode == 173)
        {
            buffer.skip(4);
        }
        else if (opcode == 177 || opcode == 179 || opcode == 188 || opcode == 189)
        {
            buffer.skip(0);
        }
        else if (opcode == 178)
        {
            buffer.skip(1);
        }
        else if (opcode == 186)
        {
            buffer.skip(1);
        }
        else if (opcode >= 190 && opcode < 196)
        {
            cursors[opcode - 190] = buffer.readUnsignedShort();
        }
        else if (opcode == 196 || opcode == 197)
        {
            buffer.skip(1);
        }
        else if (opcode == 198 || opcode == 199 || opcode == 200 || opcode == 203)
        {
            buffer.skip(0);
        }
        else if (opcode == 202)
        {
            buffer.skip(1);
        }
        else if (opcode == 204)
        {
            int count = buffer.readUnsignedByte();
            for (int i = 0; i < count; ++i)
            {
                buffer.skip(kOp204EntryBytes);
            }
        }
        else if (opcode == 205 || opcode == 209)
        {
            skipOverrideBlock(buffer, opcode == 209);
        }
        else if (opcode == 206)
        {
            buffer.skip(2);
            buffer.skip(buffer.readUnsignedByte() * kOp206EntryBytes);
        }
        else if (opcode == 250 || opcode == 251 || opcode == 253 || opcode == 254)
        {
            buffer.skip(1);
        }
        else if (opcode == 252 || opcode == 255)
        {
            buffer.skip(6);
        }
        else if (opcode == 201)
        {
            buffer.readSmart();
            buffer.readSmart();
            buffer.readSmart();
            buffer.readSmart();
            buffer.readSmart();
            buffer.readSmart();
        }
        else if (opcode == 249)
        {
            int count = buffer.readUnsignedByte();
            for (int i = 0; i < count; ++i)
            {
                bool isString = buffer.readUnsignedByte() == 1;
                int key = buffer.readMediumInt();
                if (isString)
                {
                    params[key] = buffer.readString();
                }
                else
                {
                    params[key] = buffer.readInt();
                }
            }
        }
        else
        {
            // The client has no fallback for an unknown opcode, and its payload width is
            // unknown, so stop rather than read the rest of the stream out of alignment.
            unknownOpcode = opcode;
            break;
        }
    }
}

void LocationType::decodeTransforms(RSBuffer &buffer, unsigned char opcode)
{
    // 207 and 208 are 77 and 92 with a 24-bit varbit id; 92 and 208 add a default id.
    const bool isExtendedVarbit = opcode == 207 || opcode == 208;
    const bool hasDefault = opcode == 92 || opcode == 208;
    if (isExtendedVarbit)
    {
        varbitId = buffer.readMediumInt();
        varbitId = varbitId == kNone24 ? -1 : varbitId;
    }
    else
    {
        varbitId = buffer.readUnsignedShort();
        varbitId = varbitId == kNone16 ? -1 : varbitId;
    }
    varpId = buffer.readUnsignedShort();
    varpId = varpId == kNone16 ? -1 : varpId;
    const int defaultId = hasDefault ? buffer.readBigSmart() : -1;
    int size = buffer.readSmart();
    transforms.resize(size + 2);
    for (int i = 0; i <= size; i++)
    {
        transforms[i] = buffer.readBigSmart();
    }
    transforms[size + 1] = defaultId;
}

void ItemType::decode(RSBuffer &buffer)
{
    while (buffer.remaining() > 0)
    {
        unsigned char opcode = buffer.readUnsignedByte();
        if (opcode == 0)
        {
            break;
        }
        else if (opcode == 1)
        {
            modelID = buffer.readSmartInt();
        }
        else if (opcode == 2)
        {
            name = buffer.readString();
        }
        else if (opcode == 3)
        {
            effect = buffer.readString();
        }
        else if (opcode == 4)
        {
            modelZoom = buffer.readUnsignedShort();
        }
        else if (opcode == 5)
        {
            modelRotationX = buffer.readUnsignedShort();
        }
        else if (opcode == 6)
        {
            modelRotationY = buffer.readUnsignedShort();
        }
        else if (opcode == 7)
        {
            modelOffsetX = buffer.readUnsignedShort();
            if (modelOffsetX > 32767)
                modelOffsetX -= 65536;
        }
        else if (opcode == 8)
        {
            modelOffsetY = buffer.readUnsignedShort();
            if (modelOffsetY > 32767)
                modelOffsetY -= 65536;
        }
        else if (opcode == 9)
        {
            int count = buffer.readUnsignedByte();
            modelIds.assign(count, 0);
            for (int i = 0; i < count; ++i)
            {
                modelIds[i] = buffer.readBigSmart();
            }
        }
        else if (opcode == 11)
        {
            isStackable = true;
        }
        else if (opcode == 12)
        {
            shopPrice = buffer.readInt();
        }
        else if (opcode == 13)
        {
            wearpos = buffer.readByte();
        }
        else if (opcode == 14)
        {
            wearpos2 = buffer.readByte();
        }
        else if (opcode == 15)
        {
            op15Bool = true;
        }
        else if (opcode == 16)
        {
            isMembers = true;
        }
        else if (opcode == 18)
        {
            multistackSize = buffer.readUnsignedShort();
        }
        else if (opcode == 23)
        {
            maleModel1 = buffer.readSmartInt();
        }
        else if (opcode == 24)
        {
            maleModel2 = buffer.readSmartInt();
        }
        else if (opcode == 25)
        {
            femaleModel1 = buffer.readSmartInt();
        }
        else if (opcode == 26)
        {
            femaleModel2 = buffer.readSmartInt();
        }
        else if (opcode == 27)
        {
            wearpos3 = buffer.readByte();
        }
        else if (opcode >= 30 && opcode <= 34)
        {
            groundOptions[opcode - 30] = buffer.readString();
        }
        else if (opcode >= 35 && opcode <= 39)
        {
            componentOptions[opcode - 35] = buffer.readString();
        }
        else if (opcode == 40)
        {
            int count = buffer.readSmart();
            originalColors.resize(count);
            replacementColors.resize(count);
            for (int i = 0; i < count; ++i)
            {
                originalColors[i] = static_cast<uint16_t>(buffer.readUnsignedShort());
                replacementColors[i] = static_cast<uint16_t>(buffer.readUnsignedShort());
            }
        }
        else if (opcode == 41)
        {
            int count = buffer.readSmart();
            originalTextures.resize(count);
            replacementTextures.resize(count);
            for (int i = 0; i < count; ++i)
            {
                originalTextures[i] = static_cast<uint16_t>(buffer.readUnsignedShort());
                replacementTextures[i] = static_cast<uint16_t>(buffer.readUnsignedShort());
            }
        }
        else if (opcode == 42)
        {
            int count = buffer.readSmart();
            recolorPalette.resize(count);
            for (int i = 0; i < count; ++i)
            {
                recolorPalette[i] = buffer.readByte();
            }
        }
        else if (opcode == 43)
        {
            buffer.skip(4);
        }
        else if (opcode == 44 || opcode == 45)
        {
            buffer.skip(2);
        }
        else if (opcode >= 46 && opcode <= 56)
        {
            // Additional model ids for slots 1-11; slot 0 is the base modelID from opcode 1.
            if (modelIds.size() < 12)
            {
                modelIds.resize(12, -1);
            }
            modelIds[opcode - 45] = buffer.readBigSmart();
        }
        else if (opcode == 65)
        {
            isAllowedOnGE = true;
        }
        else if (opcode == 69)
        {
            geBuyLimit = buffer.readInt();
        }
        else if (opcode == 78)
        {
            maleModel3 = buffer.readSmartInt();
        }
        else if (opcode == 79)
        {
            femaleModel3 = buffer.readSmartInt();
        }
        else if (opcode == 90)
        {
            maleHeadModel1 = buffer.readSmartInt();
        }
        else if (opcode == 91)
        {
            femaleHeadModel1 = buffer.readSmartInt();
        }
        else if (opcode == 92)
        {
            maleHeadModel2 = buffer.readSmartInt();
        }
        else if (opcode == 93)
        {
            femaleHeadModel2 = buffer.readSmartInt();
        }
        else if (opcode == 94)
        {
            category = buffer.readUnsignedShort();
        }
        else if (opcode == 95)
        {
            modelAngleZ = buffer.readUnsignedShort();
        }
        else if (opcode == 96)
        {
            searchable = buffer.readUnsignedByte();
        }
        else if (opcode == 97)
        {
            notedID = buffer.readUnsignedShort();
        }
        else if (opcode == 98)
        {
            templateID = buffer.readUnsignedShort();
        }
        else if (opcode >= 100 && opcode <= 109)
        {
            int stackId = buffer.readUnsignedShort();
            int stackAmount = buffer.readUnsignedShort();
            stackIDs[opcode - 100] = std::make_pair(stackId, stackAmount);
        }
        else if (opcode == 110)
        {
            resizeX = buffer.readUnsignedShort();
        }
        else if (opcode == 111)
        {
            resizeY = buffer.readUnsignedShort();
        }
        else if (opcode == 112)
        {
            resizeZ = buffer.readUnsignedShort();
        }
        else if (opcode == 113)
        {
            ambient = buffer.readByte();
        }
        else if (opcode == 114)
        {
            contrast = buffer.readByte() * 5;
        }
        else if (opcode == 115)
        {
            teamId = static_cast<int8_t>(buffer.readSmart());
        }
        else if (opcode == 121)
        {
            lentItemId = buffer.readUnsignedShort();
        }
        else if (opcode == 122)
        {
            lendTemplate = buffer.readUnsignedShort();
        }
        else if (opcode == 125)
        {
            maleModelOffsetX = buffer.readByte() << 2;
            maleModelOffsetY = buffer.readByte() << 2;
            maleModelOffsetZ = buffer.readByte() << 2;
        }
        else if (opcode == 126)
        {
            femaleModelOffsetX = buffer.readByte() << 2;
            femaleModelOffsetY = buffer.readByte() << 2;
            femaleModelOffsetZ = buffer.readByte() << 2;
        }
        else if (opcode >= 127 && opcode <= 130)
        {
            buffer.skip(3);
        }
        else if (opcode == 131)
        {
            buffer.readString();
        }
        else if (opcode == 132)
        {
            int count = buffer.readSmart();
            quests.resize(count);
            for (int i = 0; i < count; ++i)
            {
                quests[i] = buffer.readUnsignedShort();
            }
        }
        else if (opcode == 134)
        {
            pickSizeShift = buffer.readSmart();
        }
        else if (opcode == 139)
        {
            bindId = buffer.readUnsignedShort();
        }
        else if (opcode == 140)
        {
            boundTemplate = buffer.readUnsignedShort();
        }
        else if (opcode >= 142 && opcode <= 146)
        {
            groundCursors[opcode - 142] = buffer.readUnsignedShort();
        }
        else if (opcode == 147)
        {
            buffer.skip(2);
        }
        else if (opcode >= 150 && opcode <= 154)
        {
            inventoryCursors[opcode - 150] = buffer.readUnsignedShort();
        }
        else if (opcode == 156)
        {
            buffer.skip(0);
        }
        else if (opcode == 157)
        {
            randomizeGroundPos = true;
        }
        else if (opcode == 161)
        {
            shardItemId = buffer.readUnsignedShort();
        }
        else if (opcode == 162)
        {
            shardTemplateId = buffer.readUnsignedShort();
        }
        else if (opcode == 163)
        {
            shardCombineAmount = static_cast<uint16_t>(buffer.readUnsignedShort());
        }
        else if (opcode == 164)
        {
            shardName = buffer.readString();
        }
        else if (opcode == 165)
        {
            neverStackable = true;
        }
        else if (opcode == 167 || opcode == 168 || opcode == 178)
        {
            buffer.skip(0);
        }
        else if (opcode == 181)
        {
            shopPrice = buffer.readLong();
        }
        else if (opcode == 182)
        {
            op182Value = buffer.readMediumInt();
        }
        else if (opcode >= 190 && opcode <= 199)
        {
            // 24-bit id variant of opcodes 100-109, for stack link ids above 65535.
            int stackId = buffer.readMediumInt();
            int stackAmount = buffer.readUnsignedShort();
            stackIDs[opcode - 190] = std::make_pair(stackId, stackAmount);
        }
        else if (opcode == 201)
        {
            notedID = buffer.readMediumInt();
        }
        else if (opcode == 202)
        {
            templateID = buffer.readMediumInt();
        }
        else if (opcode == 203)
        {
            lentItemId = buffer.readMediumInt();
        }
        else if (opcode == 204)
        {
            lendTemplate = buffer.readMediumInt();
        }
        else if (opcode == 205)
        {
            bindId = buffer.readMediumInt();
        }
        else if (opcode == 206)
        {
            boundTemplate = buffer.readMediumInt();
        }
        else if (opcode == 207)
        {
            shardItemId = buffer.readMediumInt();
        }
        else if (opcode == 208)
        {
            shardTemplateId = buffer.readMediumInt();
        }
        else if (opcode == 242)
        {
            buffer.readSmartInt();
            buffer.readSmartInt();
        }
        else if (opcode >= 243 && opcode <= 248)
        {
            buffer.readSmartInt();
        }
        else if (opcode == 249)
        {
            int count = buffer.readUnsignedByte();
            for (int i = 0; i < count; i++)
            {
                bool isString = buffer.readUnsignedByte() == 1;
                int key = buffer.readMediumInt();
                if (isString)
                {
                    params[key] = buffer.readString();
                }
                else
                {
                    params[key] = buffer.readInt();
                }
            }
        }
        else
        {
            // An unknown opcode's payload width is unknown, so stop rather than read the
            // rest of the record out of alignment as further opcodes.
            unknownOpcode = opcode;
            break;
        }
    }
}

void ParamType::decode(RSBuffer &buffer)
{
    while (buffer.remaining())
    {
        unsigned char opcode = buffer.readUnsignedByte();
        if (opcode == 0)
        {
            break;
        }
        if (opcode == 1)
        {
            type = ScriptVarType::getByChar(ScriptVarType::cp1252ToUnicode(buffer.readByte()));
        }
        else if (opcode == 2)
        {
            defaultInt = buffer.readInt();
        }
        else if (opcode == 4)
        {
            autoDisable = false;
        }
        else if (opcode == 5)
        {
            defaultString = buffer.readString();
        }
        else if (opcode == 101)
        {
            type = ScriptVarType::getScriptVarTypeById(buffer.readSmart());
        }
        else
        {
            // An unknown opcode's payload width is unknown, so stop rather than read the
            // rest of the record out of alignment as further opcodes.
            unknownOpcode = opcode;
            break;
        }
    }
}

void InventoryType::decode(RSBuffer &buffer)
{
    while (buffer.remaining())
    {
        unsigned char opcode = buffer.readUnsignedByte();
        if (opcode == 0)
        {
            break;
        }
        if (opcode == 2)
        {
            capacity = buffer.readUnsignedShort();
        }
        else if (opcode == 4)
        {
            size_t size = buffer.readUnsignedByte();
            stackIds.resize(size);
            stackAmounts.resize(size);
            for (size_t i = 0; i < size; i++)
            {
                stackIds[i] = buffer.readUnsignedShort();
                stackAmounts[i] = buffer.readUnsignedShort();
            }
        }
        else if (opcode == 21)
        {
            // 24-bit id variant of opcode 4, for stock item ids above 65535.
            size_t size = buffer.readUnsignedByte();
            stackIds.resize(size);
            stackAmounts.resize(size);
            for (size_t i = 0; i < size; i++)
            {
                stackIds[i] = buffer.readMediumInt();
                stackAmounts[i] = buffer.readUnsignedShort();
            }
        }
        else if (opcode == 24)
        {
            hasOp24 = true;
        }
        else
        {
            // An unknown opcode's payload width is unknown, so stop rather than read the
            // rest of the record out of alignment as further opcodes.
            unknownOpcode = opcode;
            break;
        }
    }
}

void EnumType::decode(RSBuffer &buffer)
{
    while (buffer.remaining() > 0)
    {
        unsigned char opcode = buffer.readUnsignedByte();
        if (opcode == 0)
        {
            break;
        }
        if (opcode == 1)
        {
            inputTypeId = static_cast<int>(ScriptVarType::cp1252ToUnicode(buffer.readByte()));
        }
        else if (opcode == 2)
        {
            outputTypeId = static_cast<int>(ScriptVarType::cp1252ToUnicode(buffer.readByte()));
        }
        else if (opcode == 3)
        {
            stringDefault = buffer.readString();
        }
        else if (opcode == 4)
        {
            intDefault = buffer.readInt();
        }
        else if (opcode == 5 || opcode == 6)
        {
            entryCount = buffer.readUnsignedShort();
            for (int i = 0; i < entryCount; i++)
            {
                int key = buffer.readInt();
                if (opcode == 5)
                {
                    entries[key] = buffer.readString();
                }
                else
                {
                    entries[key] = buffer.readInt();
                }
            }
        }
        else if (opcode == 7 || opcode == 8)
        {
            (void) buffer.readUnsignedShort(); // arraySize, currently unused
            entryCount = buffer.readUnsignedShort();
            for (int i = 0; i < entryCount; i++)
            {
                int arrayIndex = buffer.readUnsignedShort();
                if (opcode == 7)
                {
                    entries[arrayIndex] = buffer.readString();
                }
                else
                {
                    entries[arrayIndex] = buffer.readInt();
                }
            }
        }
        else if (opcode == 101)
        {
            inputTypeId = buffer.readSmart();
        }
        else if (opcode == 102)
        {
            outputTypeId = buffer.readSmart();
        }
        else
        {
            // An unknown opcode's payload width is unknown, so stop rather than read the
            // rest of the record out of alignment as further opcodes.
            unknownOpcode = opcode;
            break;
        }
    }
}

void StructType::decode(RSBuffer &buffer)
{
    while (buffer.remaining() > 0)
    {
        unsigned char opcode = buffer.readUnsignedByte();
        if (opcode == 0)
        {
            break;
        }
        if (opcode == 249)
        {
            int count = buffer.readUnsignedByte();
            for (int i = 0; i < count; ++i)
            {
                bool isString = buffer.readUnsignedByte() == 1;
                int key = buffer.readMediumInt();
                if (isString)
                {
                    params[key] = buffer.readString();
                }
                else
                {
                    params[key] = buffer.readInt();
                }
            }
        }
        else
        {
            // An unknown opcode's payload width is unknown, so stop rather than read the
            // rest of the record out of alignment as further opcodes.
            unknownOpcode = opcode;
            break;
        }
    }
}

void SequenceType::decode(RSBuffer &buffer)
{
    while (buffer.remaining() > 0)
    {
        unsigned char opcode = buffer.readUnsignedByte();
        if (opcode == 0)
        {
            break;
        }
        if (opcode == 1)
        {
            int count = buffer.readUnsignedShort();
            frameLengths.resize(count);
            for (int i = 0; i < count; i++)
            {
                frameLengths[i] = buffer.readUnsignedShort();
            }
            frames.resize(count);
            for (int i = 0; i < count; i++)
            {
                frames[i] = buffer.readUnsignedShort();
            }
            for (int i = 0; i < count; i++)
            {
                frames[i] = (buffer.readUnsignedShort() << 16) + frames[i];
            }
        }
        else if (opcode == 2)
        {
            loopOffset = buffer.readUnsignedShort();
        }
        else if (opcode == 3)
        {
            const int count = buffer.readSmart();
            op3.reserve(static_cast<size_t>(count));
            for (int i = 0; i < count && !buffer.hasOverrun; i++)
            {
                op3.push_back(buffer.readSmart());
            }
        }
        else if (opcode == 5)
        {
            priority = buffer.readByte();
        }
        else if (opcode == 6)
        {
            offHand = buffer.readUnsignedShort();
        }
        else if (opcode == 7)
        {
            mainHand = buffer.readUnsignedShort();
        }
        else if (opcode == 8)
        {
            maxLoops = buffer.readUnsignedByte();
        }
        else if (opcode == 9)
        {
            animatingPrecedence = buffer.readUnsignedByte();
        }
        else if (opcode == 10)
        {
            walkingPrecedence = buffer.readUnsignedByte();
        }
        else if (opcode == 11)
        {
            replayMode = buffer.readUnsignedByte();
        }
        else if (opcode == 12 || opcode == 112)
        {
            int count = (opcode == 12) ? buffer.readUnsignedByte() : buffer.readUnsignedShort();
            secondaryFrames.resize(count);
            for (int i = 0; i < count; i++)
            {
                secondaryFrames[i] = buffer.readUnsignedShort();
            }
            for (int i = 0; i < count; i++)
            {
                secondaryFrames[i] = (buffer.readUnsignedShort() << 16) + secondaryFrames[i];
            }
        }
        else if (opcode == 13)
        {
            int count = buffer.readUnsignedShort();
            for (int i = 0; i < count; i++)
            {
                int soundCount = buffer.readUnsignedByte();
                if (soundCount > 0)
                {
                    buffer.skip(3);
                    for (int j = 1; j < soundCount; j++)
                    {
                        buffer.skip(2);
                    }
                }
            }
        }
        else if (opcode == 14 || opcode == 15)
        {
            if (opcode == 15) tweened = true;
        }
        else if (opcode == 16 || opcode == 18)
        {
        }
        else if (opcode == 17)
        {
            hasOp17 = true;
        }
        else if (opcode == 19 || opcode == 119)
        {
            (void) ((opcode == 19) ? buffer.readUnsignedByte() : buffer.readUnsignedShort());
            buffer.skip(1);
        }
        else if (opcode == 20 || opcode == 120)
        {
            (void) ((opcode == 20) ? buffer.readUnsignedByte() : buffer.readUnsignedShort());
            buffer.skip(4);
        }
        else if (opcode == 22)
        {
            buffer.skip(1);
        }
        else if (opcode == 23 || opcode == 24)
        {
            buffer.skip(2);
        }
        else if (opcode == 25)
        {
            newFramesId = buffer.readUnsignedShort();
        }
        else if (opcode == 26)
        {
            buffer.skip(4);
        }
        else if (opcode == 27)
        {
            op27 = static_cast<signed char>(buffer.readUnsignedByte());
        }
        else if (opcode == 249)
        {
            int count = buffer.readUnsignedByte();
            for (int i = 0; i < count; ++i)
            {
                bool isString = buffer.readUnsignedByte() == 1;
                int key = buffer.readMediumInt();
                if (isString)
                {
                    params[key] = buffer.readString();
                }
                else
                {
                    params[key] = buffer.readInt();
                }
            }
        }
        else
        {
            // An unknown opcode's payload width is unknown, so stop rather than read the
            // rest of the record out of alignment as further opcodes.
            unknownOpcode = opcode;
            break;
        }
    }
}

void QuestType::decode(RSBuffer &buffer)
{
    while (buffer.remaining() > 0)
    {
        unsigned char opcode = buffer.readUnsignedByte();
        if (opcode == 0)
        {
            break;
        }
        if (opcode == 1)
        {
            name = readOptionalString(buffer);
        }
        else if (opcode == 2)
        {
            listName = readOptionalString(buffer);
        }
        else if (opcode == 3)
        {
            readQuestProgressVars(buffer, false, progressVarps);
        }
        else if (opcode == 4)
        {
            readQuestProgressVars(buffer, false, progressVarbits);
        }
        else if (opcode == 5)
        {
            parentQuestId = buffer.readUnsignedShort();
        }
        else if (opcode == 6)
        {
            category = buffer.readUnsignedByte();
        }
        else if (opcode == 7)
        {
            difficulty = buffer.readUnsignedByte();
        }
        else if (opcode == 8)
        {
            membersOnly = true;
        }
        else if (opcode == 9)
        {
            questPoints = buffer.readUnsignedByte();
        }
        else if (opcode == 10)
        {
            int count = buffer.readUnsignedByte();
            startLocations.resize(count);
            for (int i = 0; i < count; i++)
            {
                startLocations[i] = buffer.readInt();
            }
        }
        else if (opcode == 12)
        {
            alternateStartLocation = buffer.readInt();
        }
        else if (opcode == 13)
        {
            int count = buffer.readUnsignedByte();
            dependentQuestIds.resize(count);
            for (int i = 0; i < count; i++)
            {
                dependentQuestIds[i] = buffer.readUnsignedShort();
            }
        }
        else if (opcode == 14)
        {
            int count = buffer.readUnsignedByte();
            skillRequirements.resize(count);
            for (int i = 0; i < count; i++)
            {
                skillRequirements[i].first = buffer.readUnsignedByte();
                skillRequirements[i].second = buffer.readUnsignedByte();
            }
        }
        else if (opcode == 15)
        {
            questPointReq = buffer.readUnsignedShort();
        }
        else if (opcode == 17)
        {
            questItemSprite = buffer.readBigSmart();
        }
        else if (opcode == 18)
        {
            readQuestVarRequirements(buffer, varpRequirements);
        }
        else if (opcode == 19)
        {
            readQuestVarRequirements(buffer, varbitRequirements);
        }
        else if (opcode == 22)
        {
            readQuestProgressVars(buffer, true, progressVarbits);
        }
        else if (opcode == 249)
        {
            int count = buffer.readUnsignedByte();
            for (int i = 0; i < count; ++i)
            {
                bool isString = buffer.readUnsignedByte() == 1;
                int key = buffer.readMediumInt();
                if (isString)
                {
                    params[key] = buffer.readString();
                }
                else
                {
                    params[key] = buffer.readInt();
                }
            }
        }
        else
        {
            // An unknown opcode's payload width is unknown, so stop rather than read the
            // rest of the record out of alignment as further opcodes.
            unknownOpcode = opcode;
            break;
        }
    }
}

void UnderlayType::decode(RSBuffer &buffer)
{
    while (buffer.remaining() > 0)
    {
        unsigned char opcode = buffer.readUnsignedByte();
        if (opcode == 0) break;

        if (opcode == 1)
        {
            color = buffer.readMediumInt();
        }
        else if (opcode == 2)
        {
            int tex = buffer.readUnsignedShort();
            texture = (tex == 65535) ? -1 : tex;
        }
        else if (opcode == 3)
        {
            buffer.skip(2);
        }
        else if (opcode == 4 || opcode == 5)
        {
        }
        else
        {
            // An unknown opcode's payload width is unknown, so stop rather than read the
            // rest of the record out of alignment as further opcodes.
            unknownOpcode = opcode;
            break;
        }
    }
}

void OverlayType::decode(RSBuffer &buffer)
{
    while (buffer.remaining() > 0)
    {
        unsigned char opcode = buffer.readUnsignedByte();
        if (opcode == 0) break;

        if (opcode == 1)
        {
            color = buffer.readMediumInt();
        }
        else if (opcode == 2)
        {
            buffer.skip(1);
        }
        else if (opcode == 3)
        {
            buffer.skip(2);
        }
        else if (opcode == 5)
        {
            visible = false;
        }
        else if (opcode == 7)
        {
            secondaryColor = buffer.readMediumInt();
        }
        else if (opcode == 8)
        {
        }
        else if (opcode == 9)
        {
            int tex = buffer.readUnsignedShort();
            texture = (tex == 65535) ? -1 : tex;
        }
        else if (opcode == 10)
        {
        }
        else if (opcode == 11)
        {
            buffer.skip(1);
        }
        else if (opcode == 12)
        {
            isWater = true;
        }
        else if (opcode == 13)
        {
            buffer.skip(3);
        }
        else if (opcode == 14)
        {
            buffer.skip(1);
        }
        else if (opcode == 16)
        {
            buffer.skip(1);
        }
        else if (opcode == 20)
        {
            buffer.skip(2);
        }
        else if (opcode == 21)
        {
            buffer.skip(1);
        }
        else if (opcode == 22)
        {
            buffer.skip(2);
        }
        else
        {
            // An unknown opcode's payload width is unknown, so stop rather than read the
            // rest of the record out of alignment as further opcodes.
            unknownOpcode = opcode;
            break;
        }
    }
}

void WorldMapElementType::decode(RSBuffer &buffer)
{
    while (buffer.remaining() > 0)
    {
        unsigned char opcode = buffer.readUnsignedByte();
        if (opcode == 0) break;

        if (opcode == 1)
        {
            spriteId = buffer.readBigSmart();
        }
        else if (opcode == 2)
        {
            spriteId2 = buffer.readBigSmart();
        }
        else if (opcode == 3)
        {
            name = buffer.readString();
        }
        else if (opcode == 4)
        {
            buffer.readMediumInt();
        }
        else if (opcode == 5)
        {
            configRef = buffer.readMediumInt();
        }
        else if (opcode == 6)
        {
            category = buffer.readUnsignedByte();
        }
        else if (opcode == 7)
        {
            buffer.readUnsignedByte();
        }
        else if (opcode == 8)
        {
            buffer.readUnsignedByte();
        }
        else if (opcode == 9)
        {
            int vb = buffer.readUnsignedShort();
            varbitId = (vb == 65535) ? -1 : vb;
            int vp = buffer.readUnsignedShort();
            varpId = (vp == 65535) ? -1 : vp;
            conditionMin = buffer.readInt();
            conditionMax = buffer.readInt();
        }
        else if (opcode >= 10 && opcode <= 14)
        {
            options[opcode - 10] = buffer.readString();
        }
        else if (opcode == 15)
        {
            int coordCount = buffer.readUnsignedByte();
            coordinates.resize(coordCount);
            for (int i = 0; i < coordCount; i++)
            {
                coordinates[i] = {static_cast<int16_t>(buffer.readUnsignedShort()),
                                  static_cast<int16_t>(buffer.readUnsignedShort())};
            }
            buffer.readInt();
            int regionCount = buffer.readUnsignedByte();
            regionIds.resize(regionCount);
            for (int i = 0; i < regionCount; i++)
            {
                regionIds[i] = buffer.readInt();
            }
            buffer.skip(coordCount);
        }
        else if (opcode == 16)
        {
        }
        else if (opcode == 17)
        {
            tooltip = buffer.readString();
        }
        else if (opcode == 18)
        {
            buffer.readBigSmart();
        }
        else if (opcode == 19)
        {
            elementId = buffer.readUnsignedShort();
        }
        else if (opcode == 20)
        {
            int vb = buffer.readUnsignedShort();
            if (vb == 65535) vb = -1;
            int vp = buffer.readUnsignedShort();
            if (vp == 65535) vp = -1;
            buffer.readInt();
            buffer.readInt();
        }
        else if (opcode == 21)
        {
            coord1 = buffer.readInt();
        }
        else if (opcode == 22)
        {
            coord2 = buffer.readInt();
        }
        else if (opcode == 23)
        {
            buffer.readUnsignedByte();
            buffer.readUnsignedByte();
            buffer.readUnsignedByte();
        }
        else if (opcode == 24)
        {
            buffer.readUnsignedShort();
            buffer.readUnsignedShort();
        }
        else if (opcode == 25)
        {
            buffer.readBigSmart();
        }
        else if (opcode == 26 || opcode == 27)
        {
            int vb = buffer.readUnsignedShort();
            varbitId = (vb == 65535) ? -1 : vb;
            int vp = buffer.readUnsignedShort();
            varpId = (vp == 65535) ? -1 : vp;
            int extra = -1;
            if (opcode == 27)
            {
                extra = buffer.readUnsignedShort();
                if (extra == 65535) extra = -1;
            }
            int count = buffer.readUnsignedByte();
            for (int i = 0; i <= count; i++)
            {
                int v = buffer.readUnsignedShort();
                if (v == 65535) v = -1;
            }
        }
        else if (opcode == 28)
        {
            buffer.readUnsignedByte();
        }
        else if (opcode == 29)
        {
            buffer.readUnsignedByte();
        }
        else if (opcode == 30)
        {
            buffer.readUnsignedByte();
        }
        else if (opcode == 250 || opcode == 251)
        {
            (opcode == 250 ? op250 : op251) = readWorldMapVarCondition(buffer);
        }
        else if (opcode == 252 || opcode == 253)
        {
            (opcode == 252 ? op252 : op253) = readWorldMapVarSwitch(buffer, opcode == 253);
        }
        else if (opcode == 249)
        {
            int count = buffer.readUnsignedByte();
            for (int i = 0; i < count; i++)
            {
                bool isString = buffer.readUnsignedByte() == 1;
                int key = buffer.readMediumInt();
                if (isString)
                    params[key] = buffer.readString();
                else
                    params[key] = buffer.readInt();
            }
        }
        else
        {
            // An unknown opcode's payload width is unknown, so stop rather than read the
            // rest of the record out of alignment as further opcodes.
            unknownOpcode = opcode;
            break;
        }
    }
}

static BaseVarType baseTypeForScriptVarId(int typeId)
{
    auto *svt = ScriptVarType::getScriptVarTypeById(typeId);
    if (svt) return svt->getBaseType();
    return BaseVarType::INTEGER;
}

static DbCellValue readBaseVarValue(RSBuffer &buffer, BaseVarType bt)
{
    switch (bt)
    {
        case BaseVarType::INTEGER:
            return buffer.readInt();
        case BaseVarType::LONG:
            return static_cast<int64_t>(buffer.readLong());
        case BaseVarType::STRING:
            return buffer.readString();
        case BaseVarType::COORDFINE:
            buffer.skip(13);
            return 0;
    }
    return 0;
}

void DbRowType::decode(RSBuffer &buffer)
{
    while (buffer.remaining() > 0)
    {
        int opcode = buffer.readUnsignedByte();
        if (opcode == 0) break;

        if (opcode == 3)
        {
            (void) buffer.readUnsignedByte();

            while (buffer.remaining() > 0)
            {
                int rowIndex = buffer.readUnsignedByte();
                if (rowIndex == 255) break;

                int columns = buffer.readUnsignedByte();
                std::vector<int> columnTypeIds(columns);
                for (int c = 0; c < columns && buffer.remaining() > 0; c++)
                    columnTypeIds[c] = buffer.readSmart();

                int length = buffer.readSmart();
                std::vector<DbCellValue> values;
                if (length > 0 && columns > 0)
                    values.reserve(static_cast<size_t>(length) * static_cast<size_t>(columns));

                bool truncated = false;
                for (int i = 0; i < length && !truncated; i++)
                {
                    for (int c = 0; c < columns; c++)
                    {
                        if (buffer.remaining() == 0) { truncated = true; break; }
                        BaseVarType bt = baseTypeForScriptVarId(columnTypeIds[c]);
                        values.push_back(readBaseVarValue(buffer, bt));
                    }
                }

                DbRowData rd;
                rd.columnTypeIds = std::move(columnTypeIds);
                rd.values = std::move(values);
                rows[rowIndex] = std::move(rd);

                if (truncated) break;
            }
        }
        else if (opcode == 4)
        {
            tableId = buffer.readVarInt();
        }
        else
        {
            // An unknown opcode's payload width is unknown, so stop rather than read the
            // rest of the record out of alignment as further opcodes.
            unknownOpcode = opcode;
            break;
        }
    }
}

bool DbRowType::hasColumnType(int scriptVarTypeId) const
{
    for (auto &[idx, rd]: rows)
    {
        for (int tid: rd.columnTypeIds)
        {
            if (tid == scriptVarTypeId) return true;
        }
    }
    return false;
}

std::vector<int> DbRowType::getIntValuesForColumnType(int scriptVarTypeId) const
{
    std::vector<int> result;
    for (auto &[idx, rd]: rows)
    {
        int cols = static_cast<int>(rd.columnTypeIds.size());
        if (cols == 0) continue;

        for (int c = 0; c < cols; c++)
        {
            if (rd.columnTypeIds[c] != scriptVarTypeId) continue;

            int length = static_cast<int>(rd.values.size()) / cols;
            for (int i = 0; i < length; i++)
            {
                int valueIdx = i * cols + c;
                if (valueIdx < static_cast<int>(rd.values.size()))
                {
                    if (auto *v = std::get_if<int>(&rd.values[valueIdx]))
                        result.push_back(*v);
                }
            }
        }
    }
    return result;
}

int DbRowType::getCol0IntKey() const
{
    auto it = rows.find(0);
    if (it == rows.end()) return -1;
    auto &rd = it->second;
    if (rd.values.empty()) return -1;
    if (auto *v = std::get_if<int>(&rd.values[0]))
        return *v;
    return -1;
}

const DbRowData *DbRowType::getRow(int rowIndex) const
{
    auto it = rows.find(rowIndex);
    if (it == rows.end()) return nullptr;
    return &it->second;
}
