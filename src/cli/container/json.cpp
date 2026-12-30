#include "json.hpp"

#include <cstdlib>

namespace mymcli::container {

namespace {

constexpr unsigned max_depth = 64;

class Parser {
public:
    explicit Parser(std::string_view text) noexcept : text_(text) {}

    Json document() {
        Json value = this->value(0);
        skip_space();
        if (at_ != text_.size()) {
            fail();
        }
        return value;
    }

private:
    [[noreturn]] static void fail() { throw Failure("a JSON document is malformed"); }

    void skip_space() noexcept {
        while (at_ < text_.size() && (text_[at_] == ' ' || text_[at_] == '\t' ||
                                      text_[at_] == '\n' || text_[at_] == '\r')) {
            ++at_;
        }
    }

    char peek() const {
        if (at_ >= text_.size()) {
            fail();
        }
        return text_[at_];
    }

    void expect(std::string_view word) {
        if (text_.substr(at_, word.size()) != word) {
            fail();
        }
        at_ += word.size();
    }

    unsigned hex4() {
        if (text_.size() - at_ < 4) {
            fail();
        }
        unsigned value = 0;
        for (unsigned index = 0; index < 4; ++index) {
            const char digit = text_[at_++];
            value <<= 4;
            if (digit >= '0' && digit <= '9') {
                value |= static_cast<unsigned>(digit - '0');
            } else if (digit >= 'a' && digit <= 'f') {
                value |= static_cast<unsigned>(digit - 'a' + 10);
            } else if (digit >= 'A' && digit <= 'F') {
                value |= static_cast<unsigned>(digit - 'A' + 10);
            } else {
                fail();
            }
        }
        return value;
    }

    static void append_utf8(std::string& out, unsigned code) {
        if (code < 0x80) {
            out += static_cast<char>(code);
        } else if (code < 0x800) {
            out += static_cast<char>(0xc0 | (code >> 6));
            out += static_cast<char>(0x80 | (code & 0x3f));
        } else if (code < 0x10000) {
            out += static_cast<char>(0xe0 | (code >> 12));
            out += static_cast<char>(0x80 | ((code >> 6) & 0x3f));
            out += static_cast<char>(0x80 | (code & 0x3f));
        } else {
            out += static_cast<char>(0xf0 | (code >> 18));
            out += static_cast<char>(0x80 | ((code >> 12) & 0x3f));
            out += static_cast<char>(0x80 | ((code >> 6) & 0x3f));
            out += static_cast<char>(0x80 | (code & 0x3f));
        }
    }

    std::string string() {
        expect("\"");
        std::string out;
        for (;;) {
            const char next = peek();
            ++at_;
            if (next == '"') {
                return out;
            }
            if (static_cast<unsigned char>(next) < 0x20) {
                fail();
            }
            if (next != '\\') {
                out += next;
                continue;
            }
            const char escape = peek();
            ++at_;
            switch (escape) {
            case '"':
            case '\\':
            case '/':
                out += escape;
                break;
            case 'b':
                out += '\b';
                break;
            case 'f':
                out += '\f';
                break;
            case 'n':
                out += '\n';
                break;
            case 'r':
                out += '\r';
                break;
            case 't':
                out += '\t';
                break;
            case 'u': {
                unsigned code = hex4();
                if (code >= 0xd800 && code < 0xdc00) {
                    // The first half of a pair; the second must follow.
                    expect("\\u");
                    const unsigned low = hex4();
                    if (low < 0xdc00 || low >= 0xe000) {
                        fail();
                    }
                    code = 0x10000 + ((code - 0xd800) << 10) + (low - 0xdc00);
                } else if (code >= 0xdc00 && code < 0xe000) {
                    fail();
                }
                append_utf8(out, code);
                break;
            }
            default:
                fail();
            }
        }
    }

    double number() {
        const std::size_t start = at_;
        const auto digits = [&] {
            const std::size_t first = at_;
            while (at_ < text_.size() && text_[at_] >= '0' && text_[at_] <= '9') {
                ++at_;
            }
            if (at_ == first) {
                fail();
            }
        };
        if (peek() == '-') {
            ++at_;
        }
        if (peek() == '0') {
            ++at_;
        } else {
            digits();
        }
        if (at_ < text_.size() && text_[at_] == '.') {
            ++at_;
            digits();
        }
        if (at_ < text_.size() && (text_[at_] == 'e' || text_[at_] == 'E')) {
            ++at_;
            if (at_ < text_.size() && (text_[at_] == '+' || text_[at_] == '-')) {
                ++at_;
            }
            digits();
        }
        const std::string token(text_.substr(start, at_ - start));
        return std::strtod(token.c_str(), nullptr);
    }

    Json value(unsigned depth) {
        if (depth > max_depth) {
            fail();
        }
        skip_space();
        Json out;
        switch (peek()) {
        case '{':
            ++at_;
            out.kind = Json::Kind::object;
            skip_space();
            if (peek() == '}') {
                ++at_;
                return out;
            }
            for (;;) {
                skip_space();
                std::string name = string();
                skip_space();
                expect(":");
                out.values.push_back(value(depth + 1));
                out.names.push_back(std::move(name));
                skip_space();
                if (peek() == ',') {
                    ++at_;
                    continue;
                }
                expect("}");
                return out;
            }
        case '[':
            ++at_;
            out.kind = Json::Kind::array;
            skip_space();
            if (peek() == ']') {
                ++at_;
                return out;
            }
            for (;;) {
                out.items.push_back(value(depth + 1));
                skip_space();
                if (peek() == ',') {
                    ++at_;
                    continue;
                }
                expect("]");
                return out;
            }
        case '"':
            out.kind = Json::Kind::string;
            out.string = string();
            return out;
        case 't':
            expect("true");
            out.kind = Json::Kind::boolean;
            out.boolean = true;
            return out;
        case 'f':
            expect("false");
            out.kind = Json::Kind::boolean;
            return out;
        case 'n':
            expect("null");
            return out;
        default:
            out.kind = Json::Kind::number;
            out.number = number();
            return out;
        }
    }

    std::string_view text_;
    std::size_t at_ = 0;
};

} // namespace

Json Json::parse(std::string_view text) {
    return Parser(text).document();
}

const Json* Json::find(std::string_view name) const noexcept {
    const Json* found = nullptr;
    for (std::size_t index = 0; index < names.size(); ++index) {
        if (names[index] == name) {
            found = &values[index];
        }
    }
    return found;
}

std::string Json::text(std::string_view name) const {
    const Json* const member = find(name);
    return member != nullptr && member->is(Kind::string) ? member->string : std::string();
}

std::vector<std::string> Json::strings(std::string_view name) const {
    std::vector<std::string> out;
    const Json* const member = find(name);
    if (member == nullptr || member->is(Kind::null)) {
        return out;
    }
    if (!member->is(Kind::array)) {
        throw Failure("a list of strings in the image's configuration is not one");
    }
    for (const Json& item : member->items) {
        if (!item.is(Kind::string)) {
            throw Failure("a list of strings in the image's configuration is not one");
        }
        out.push_back(item.string);
    }
    return out;
}

} // namespace mymcli::container
