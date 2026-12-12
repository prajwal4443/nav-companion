#include "NavFrame.h"

#include <cmath>
#include <cstdlib>
#include <map>
#include <memory>

namespace board {

const char *describeTurn(TurnCode turn) {
    switch (turn) {
        case TurnCode::STRAIGHT: return "straight";
        case TurnCode::LEFT: return "left";
        case TurnCode::RIGHT: return "right";
        case TurnCode::SLIGHT_LEFT: return "slightLeft";
        case TurnCode::SLIGHT_RIGHT: return "slightRight";
        case TurnCode::U_TURN: return "uTurn";
        case TurnCode::FINISH: return "finish";
    }
    return "straight";
}

namespace {

// A parsed JSON value. Numbers keep their source text so integers are checked exactly.
struct JsonValue {
    enum class Kind { NULL_VALUE, BOOLEAN, NUMBER, STRING, ARRAY, OBJECT };
    Kind kind = Kind::NULL_VALUE;
    double number = 0;
    std::string text;
    std::vector<JsonValue> elements;
    std::map<std::string, JsonValue> members;
};

// Strict RFC 8259 parser: no comments, no trailing commas, no duplicate keys, nothing after the root value.
class JsonParser {
public:
    JsonParser(const uint8_t *bytes, size_t length) : bytes(bytes), length(length) {}

    bool parseDocument(JsonValue &root) {
        skipWhitespace();
        if (!parseValue(root, 0)) return false;
        skipWhitespace();
        return position == length;
    }

private:
    static constexpr int MAX_DEPTH = 16;
    const uint8_t *bytes;
    size_t length;
    size_t position = 0;

    void skipWhitespace() {
        while (position < length && (bytes[position] == ' ' || bytes[position] == '\t' || bytes[position] == '\n' ||
                                     bytes[position] == '\r')) {
            position++;
        }
    }

    bool consumeLiteral(const char *literal) {
        size_t literalLength = std::char_traits<char>::length(literal);
        if (length - position < literalLength) return false;
        for (size_t index = 0; index < literalLength; index++) {
            if (bytes[position + index] != static_cast<uint8_t>(literal[index])) return false;
        }
        position += literalLength;
        return true;
    }

    bool parseValue(JsonValue &value, int depth) {
        if (depth > MAX_DEPTH || position >= length) return false;
        uint8_t first = bytes[position];
        if (first == '{') return parseObject(value, depth);
        if (first == '[') return parseArray(value, depth);
        if (first == '"') {
            value.kind = JsonValue::Kind::STRING;
            return parseString(value.text);
        }
        if (first == 't' || first == 'f') {
            value.kind = JsonValue::Kind::BOOLEAN;
            return consumeLiteral(first == 't' ? "true" : "false");
        }
        if (first == 'n') {
            value.kind = JsonValue::Kind::NULL_VALUE;
            return consumeLiteral("null");
        }
        return parseNumber(value);
    }

    bool parseObject(JsonValue &value, int depth) {
        value.kind = JsonValue::Kind::OBJECT;
        position++;
        skipWhitespace();
        if (position < length && bytes[position] == '}') {
            position++;
            return true;
        }
        while (true) {
            skipWhitespace();
            if (position >= length || bytes[position] != '"') return false;
            std::string key;
            if (!parseString(key)) return false;
            skipWhitespace();
            if (position >= length || bytes[position] != ':') return false;
            position++;
            skipWhitespace();
            JsonValue member;
            if (!parseValue(member, depth + 1)) return false;
            if (!value.members.emplace(key, std::move(member)).second) return false;  // duplicate key
            skipWhitespace();
            if (position >= length) return false;
            if (bytes[position] == ',') {
                position++;
                continue;
            }
            if (bytes[position] == '}') {
                position++;
                return true;
            }
            return false;
        }
    }

    bool parseArray(JsonValue &value, int depth) {
        value.kind = JsonValue::Kind::ARRAY;
        position++;
        skipWhitespace();
        if (position < length && bytes[position] == ']') {
            position++;
            return true;
        }
        while (true) {
            skipWhitespace();
            JsonValue element;
            if (!parseValue(element, depth + 1)) return false;
            value.elements.push_back(std::move(element));
            skipWhitespace();
            if (position >= length) return false;
            if (bytes[position] == ',') {
                position++;
                continue;
            }
            if (bytes[position] == ']') {
                position++;
                return true;
            }
            return false;
        }
    }

    bool parseHexDigits(uint32_t &codeUnit) {
        if (length - position < 4) return false;
        codeUnit = 0;
        for (int digitIndex = 0; digitIndex < 4; digitIndex++) {
            uint8_t digit = bytes[position++];
            codeUnit <<= 4;
            if (digit >= '0' && digit <= '9') {
                codeUnit |= digit - '0';
            } else if (digit >= 'a' && digit <= 'f') {
                codeUnit |= digit - 'a' + 10;
            } else if (digit >= 'A' && digit <= 'F') {
                codeUnit |= digit - 'A' + 10;
            } else {
                return false;
            }
        }
        return true;
    }

    static void appendUtf8(std::string &text, uint32_t codePoint) {
        if (codePoint < 0x80) {
            text += static_cast<char>(codePoint);
        } else if (codePoint < 0x800) {
            text += static_cast<char>(0xC0 | (codePoint >> 6));
            text += static_cast<char>(0x80 | (codePoint & 0x3F));
        } else if (codePoint < 0x10000) {
            text += static_cast<char>(0xE0 | (codePoint >> 12));
            text += static_cast<char>(0x80 | ((codePoint >> 6) & 0x3F));
            text += static_cast<char>(0x80 | (codePoint & 0x3F));
        } else {
            text += static_cast<char>(0xF0 | (codePoint >> 18));
            text += static_cast<char>(0x80 | ((codePoint >> 12) & 0x3F));
            text += static_cast<char>(0x80 | ((codePoint >> 6) & 0x3F));
            text += static_cast<char>(0x80 | (codePoint & 0x3F));
        }
    }

    bool parseString(std::string &text) {
        position++;  // opening quote
        while (position < length) {
            uint8_t character = bytes[position++];
            if (character == '"') return true;
            if (character < 0x20) return false;
            if (character != '\\') {
                text += static_cast<char>(character);
                continue;
            }
            if (position >= length) return false;
            uint8_t escaped = bytes[position++];
            switch (escaped) {
                case '"': text += '"'; break;
                case '\\': text += '\\'; break;
                case '/': text += '/'; break;
                case 'b': text += '\b'; break;
                case 'f': text += '\f'; break;
                case 'n': text += '\n'; break;
                case 'r': text += '\r'; break;
                case 't': text += '\t'; break;
                case 'u': {
                    uint32_t codeUnit = 0;
                    if (!parseHexDigits(codeUnit)) return false;
                    if (codeUnit >= 0xD800 && codeUnit <= 0xDBFF) {
                        uint32_t lowUnit = 0;
                        if (!consumeLiteral("\\u") || !parseHexDigits(lowUnit)) return false;
                        if (lowUnit < 0xDC00 || lowUnit > 0xDFFF) return false;
                        codeUnit = 0x10000 + ((codeUnit - 0xD800) << 10) + (lowUnit - 0xDC00);
                    } else if (codeUnit >= 0xDC00 && codeUnit <= 0xDFFF) {
                        return false;
                    }
                    appendUtf8(text, codeUnit);
                    break;
                }
                default: return false;
            }
        }
        return false;
    }

    bool consumeDigits() {
        size_t start = position;
        while (position < length && bytes[position] >= '0' && bytes[position] <= '9') position++;
        return position > start;
    }

    bool parseNumber(JsonValue &value) {
        size_t start = position;
        if (position < length && bytes[position] == '-') position++;
        if (position >= length) return false;
        if (bytes[position] == '0') {
            position++;
        } else if (!consumeDigits()) {
            return false;
        }
        if (position < length && bytes[position] == '.') {
            position++;
            if (!consumeDigits()) return false;
        }
        if (position < length && (bytes[position] == 'e' || bytes[position] == 'E')) {
            position++;
            if (position < length && (bytes[position] == '+' || bytes[position] == '-')) position++;
            if (!consumeDigits()) return false;
        }
        value.kind = JsonValue::Kind::NUMBER;
        value.text.assign(reinterpret_cast<const char *>(bytes + start), position - start);
        value.number = std::strtod(value.text.c_str(), nullptr);
        return true;
    }
};

// The member's value, or null when the key is absent or JSON null.
const JsonValue *lookupValue(const JsonValue &root, const char *key) {
    auto found = root.members.find(key);
    if (found == root.members.end() || found->second.kind == JsonValue::Kind::NULL_VALUE) return nullptr;
    return &found->second;
}

bool parseString(const JsonValue &value, std::string &text) {
    if (value.kind != JsonValue::Kind::STRING) return false;
    text = value.text;
    return true;
}

// Whole numbers only (3 and 3.0 are accepted, 3.5 is not), within Int32 range.
bool parseInt(const JsonValue &value, int &number) {
    if (value.kind != JsonValue::Kind::NUMBER) return false;
    double parsed = value.number;
    if (!std::isfinite(parsed) || std::floor(parsed) != parsed) return false;
    if (parsed < -2147483648.0 || parsed > 2147483647.0) return false;
    number = static_cast<int>(parsed);
    return true;
}

bool parseTurn(const std::string &code, TurnCode &turn) {
    static const std::pair<const char *, TurnCode> turnCodes[] = {
        {"S", TurnCode::STRAIGHT},     {"L", TurnCode::LEFT},          {"R", TurnCode::RIGHT},
        {"SL", TurnCode::SLIGHT_LEFT}, {"SR", TurnCode::SLIGHT_RIGHT}, {"U", TurnCode::U_TURN},
        {"F", TurnCode::FINISH},
    };
    for (const auto &turnCode : turnCodes) {
        if (code == turnCode.first) {
            turn = turnCode.second;
            return true;
        }
    }
    return false;
}

// An array of arrays of integers; a null element anywhere rejects it.
bool parsePointList(const JsonValue &value, PointList &pointList) {
    if (value.kind != JsonValue::Kind::ARRAY) return false;
    for (const JsonValue &pair : value.elements) {
        if (pair.kind != JsonValue::Kind::ARRAY) return false;
        std::vector<int> coordinates;
        for (const JsonValue &coordinate : pair.elements) {
            int number = 0;
            if (!parseInt(coordinate, number)) return false;
            coordinates.push_back(number);
        }
        pointList.push_back(coordinates);
    }
    return true;
}

bool readRequiredString(const JsonValue &root, const char *key, std::string &text) {
    const JsonValue *value = lookupValue(root, key);
    return value != nullptr && parseString(*value, text);
}

bool readRequiredInt(const JsonValue &root, const char *key, int &number) {
    const JsonValue *value = lookupValue(root, key);
    return value != nullptr && parseInt(*value, number);
}

bool readOptionalInt(const JsonValue &root, const char *key, std::optional<int> &number) {
    const JsonValue *value = lookupValue(root, key);
    if (value == nullptr) return true;
    int parsed = 0;
    if (!parseInt(*value, parsed)) return false;
    number = parsed;
    return true;
}

}  // namespace

namespace NavPacketCodec {

bool decodePacket(const uint8_t *packet, size_t length, NavFrame &frame) {
    JsonValue root;
    JsonParser parser(packet, length);
    if (!parser.parseDocument(root) || root.kind != JsonValue::Kind::OBJECT) return false;

    NavFrame decoded;
    std::string turnCode;
    if (!readRequiredString(root, "t", decoded.time)) return false;
    if (!readRequiredInt(root, "spd", decoded.speedKmh)) return false;
    if (!readRequiredInt(root, "dist", decoded.distanceToTurnMeters)) return false;
    if (!readRequiredString(root, "turn", turnCode) || !parseTurn(turnCode, decoded.turn)) return false;
    if (!readRequiredString(root, "st", decoded.street)) return false;

    if (const JsonValue *pointsValue = lookupValue(root, "pts")) {
        PointList pointList;
        if (!parsePointList(*pointsValue, pointList)) return false;
        decoded.points = pointList;
    }
    if (const JsonValue *roadsValue = lookupValue(root, "rd")) {
        if (roadsValue->kind != JsonValue::Kind::ARRAY) return false;
        std::vector<PointList> roads;
        for (const JsonValue &roadValue : roadsValue->elements) {
            PointList road;
            if (!parsePointList(roadValue, road)) return false;
            roads.push_back(road);
        }
        decoded.nearbyRoads = roads;
    }
    if (!readOptionalInt(root, "eta", decoded.remainingSeconds)) return false;
    if (!readOptionalInt(root, "rem", decoded.remainingMeters)) return false;
    if (const JsonValue *followingValue = lookupValue(root, "nx")) {
        std::string followingCode;
        TurnCode followingTurn = TurnCode::STRAIGHT;
        if (!parseString(*followingValue, followingCode) || !parseTurn(followingCode, followingTurn)) return false;
        decoded.followingTurn = followingTurn;
    }
    if (const JsonValue *modeValue = lookupValue(root, "m")) {
        std::string modeName;
        if (!parseString(*modeValue, modeName)) return false;
        if (modeName == "map") {
            decoded.mode = NavMode::MAP;
        } else if (modeName == "px") {
            decoded.mode = NavMode::PX;
        } else {
            return false;
        }
    }
    if (!readOptionalInt(root, "sec", decoded.sectionIndex)) return false;
    if (!readOptionalInt(root, "x", decoded.localX)) return false;
    if (!readOptionalInt(root, "y", decoded.localY)) return false;
    if (!readOptionalInt(root, "hd", decoded.headingDegrees)) return false;

    frame = decoded;
    return true;
}

}  // namespace NavPacketCodec

}  // namespace board
