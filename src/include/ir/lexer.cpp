#include "ir/lexer.hpp"

#include <bit>
#include <cerrno>
#include <cmath>
#include <cstdlib>
#include <string>

namespace
{
    bool isDigit(char c) { return c >= '0' && c <= '9'; }

    bool isHexDigit(char c)
    {
        return isDigit(c) || (c >= 'a' && c <= 'f') || (c >= 'A' && c <= 'F');
    }

    bool isIdentChar(char c)
    {
        return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || isDigit(c) ||
               c == '_' || c == '$' || c == '.' || c == '-';
    }

    int hexValue(char c)
    {
        if (c >= '0' && c <= '9')
            return c - '0';
        if (c >= 'a' && c <= 'f')
            return c - 'a' + 10;
        return c - 'A' + 10;
    }

    TOOL::SourcePosition at(int line, std::size_t column)
    {
        return TOOL::SourcePosition{line, static_cast<int>(column) + 1};
    }
}

bool IR::tokenizeLine(std::string_view line, int lineNumber, std::vector<Token> &tokens,
                      TOOL::Diagnostics &diagnostics)
{
    std::size_t index = 0;
    while (index < line.size())
    {
        const char c = line[index];
        if (c == ' ' || c == '\t' || c == '\r')
        {
            ++index;
            continue;
        }
        if (c == ';')
            break; // comment to end of line

        // @name / %name, optionally quoted.
        if (c == '@' || c == '%')
        {
            Token token;
            token.kind = c == '@' ? Token::Kind::Global : Token::Kind::Local;
            token.column = static_cast<int>(index) + 1;
            ++index;
            if (index < line.size() && line[index] == '"')
            {
                ++index;
                std::string name;
                bool closed = false;
                while (index < line.size())
                {
                    const char ch = line[index++];
                    if (ch == '"')
                    {
                        closed = true;
                        break;
                    }
                    if (ch != '\\')
                    {
                        name.push_back(ch);
                        continue;
                    }
                    if (index + 1 >= line.size() || !isHexDigit(line[index]) ||
                        !isHexDigit(line[index + 1]))
                    {
                        diagnostics.error("E050", at(lineNumber, index - 1),
                                          "invalid escape in quoted name");
                        return false;
                    }
                    const int high = hexValue(line[index]);
                    const int low = hexValue(line[index + 1]);
                    name.push_back(static_cast<char>((high << 4) | low));
                    index += 2;
                }
                if (!closed)
                {
                    diagnostics.error("E050", at(lineNumber, index),
                                      "unterminated quoted name");
                    return false;
                }
                token.text = std::move(name);
            }
            else
            {
                const std::size_t start = index;
                while (index < line.size() && isIdentChar(line[index]))
                    ++index;
                if (index == start)
                {
                    diagnostics.error("E050", at(lineNumber, index),
                                      "empty identifier after '@' or '%'");
                    return false;
                }
                token.text.assign(line.substr(start, index - start));
            }
            tokens.push_back(std::move(token));
            continue;
        }

        // c"..." string constant.
        if (c == 'c' && index + 1 < line.size() && line[index + 1] == '"')
        {
            Token token;
            token.kind = Token::Kind::String;
            token.column = static_cast<int>(index) + 1;
            index += 2;
            bool closed = false;
            while (index < line.size())
            {
                const char ch = line[index++];
                if (ch == '"')
                {
                    closed = true;
                    break;
                }
                if (ch != '\\')
                {
                    token.bytes.push_back(ch);
                    continue;
                }
                if (index >= line.size())
                    break;
                const char escape = line[index];
                if (escape == '\\' || escape == '"')
                {
                    token.bytes.push_back(escape);
                    ++index;
                    continue;
                }
                if (escape == 'n')
                {
                    token.bytes.push_back('\n');
                    ++index;
                    continue;
                }
                if (escape == 't')
                {
                    token.bytes.push_back('\t');
                    ++index;
                    continue;
                }
                if (escape == 'r')
                {
                    token.bytes.push_back('\r');
                    ++index;
                    continue;
                }
                if (index + 1 < line.size() && isHexDigit(escape) &&
                    isHexDigit(line[index + 1]))
                {
                    const int high = hexValue(escape);
                    const int low = hexValue(line[index + 1]);
                    token.bytes.push_back(static_cast<char>((high << 4) | low));
                    index += 2;
                    continue;
                }
                diagnostics.error("E050", at(lineNumber, index),
                                  "invalid escape in string constant");
                return false;
            }
            if (!closed)
            {
                diagnostics.error("E050", at(lineNumber, index),
                                  "unterminated string constant");
                return false;
            }
            tokens.push_back(std::move(token));
            continue;
        }

        // String literal (used for source_filename and datalayout).
        if (c == '"')
        {
            Token token;
            token.kind = Token::Kind::String;
            token.column = static_cast<int>(index) + 1;
            ++index;
            bool closed = false;
            while (index < line.size())
            {
                const char ch = line[index++];
                if (ch == '"')
                {
                    closed = true;
                    break;
                }
                if (ch != '\\')
                {
                    token.bytes.push_back(ch);
                    continue;
                }
                if (index >= line.size())
                    break;
                const char escape = line[index];
                if (escape == '\\' || escape == '"')
                {
                    token.bytes.push_back(escape);
                    ++index;
                    continue;
                }
                if (index + 1 < line.size() && isHexDigit(escape) &&
                    isHexDigit(line[index + 1]))
                {
                    const int high = hexValue(escape);
                    const int low = hexValue(line[index + 1]);
                    token.bytes.push_back(static_cast<char>((high << 4) | low));
                    index += 2;
                    continue;
                }
                diagnostics.error("E050", at(lineNumber, index), "invalid string escape");
                return false;
            }
            if (!closed)
            {
                diagnostics.error("E050", at(lineNumber, index), "unterminated string");
                return false;
            }
            tokens.push_back(std::move(token));
            continue;
        }

        // Numbers: [-+]digits, [-+]0xHEX, [-+]digits.digits[eE[+-]digits].
        if (isDigit(c) || ((c == '-' || c == '+') && index + 1 < line.size() &&
                           (isDigit(line[index + 1]) ||
                            (line[index + 1] == '.' && index + 2 < line.size() &&
                             isDigit(line[index + 2])))))
        {
            Token token;
            token.column = static_cast<int>(index) + 1;
            const bool negative = c == '-';
            if (c == '-' || c == '+')
                ++index;
            token.negative = negative;

            if (index + 1 < line.size() && line[index] == '0' &&
                (line[index + 1] == 'x' || line[index + 1] == 'X'))
            {
                index += 2;
                const std::size_t start = index;
                while (index < line.size() && isHexDigit(line[index]))
                    ++index;
                if (index == start)
                {
                    diagnostics.error("E050", at(lineNumber, index),
                                      "hex literal has no digits");
                    return false;
                }
                errno = 0;
                char *end = nullptr;
                const std::string digits(line.substr(start, index - start));
                const unsigned long long value = std::strtoull(digits.c_str(), &end, 16);
                if (errno == ERANGE || end == nullptr || *end != '\0')
                {
                    diagnostics.error("E050", at(lineNumber, start), "invalid hex literal");
                    return false;
                }
                token.kind = Token::Kind::Integer;
                token.hex = true;
                token.hexDigits = static_cast<unsigned>(index - start);
                token.intValue = static_cast<std::uint64_t>(value);
                tokens.push_back(std::move(token));
                continue;
            }

            const std::size_t start = index;
            while (index < line.size() && isDigit(line[index]))
                ++index;
            bool isFloat = false;
            if (index < line.size() && line[index] == '.')
            {
                isFloat = true;
                ++index;
                while (index < line.size() && isDigit(line[index]))
                    ++index;
            }
            if (index < line.size() && (line[index] == 'e' || line[index] == 'E'))
            {
                const std::size_t exponent = index;
                ++index;
                if (index < line.size() && (line[index] == '+' || line[index] == '-'))
                    ++index;
                const std::size_t exponentDigits = index;
                while (index < line.size() && isDigit(line[index]))
                    ++index;
                if (index == exponentDigits)
                    index = exponent; // not an exponent after all
                else
                    isFloat = true;
            }

            if (isFloat)
            {
                std::string text;
                if (negative)
                    text.push_back('-');
                text.append(line.substr(start, index - start));
                errno = 0;
                char *end = nullptr;
                const double value = std::strtod(text.c_str(), &end);
                if (errno == ERANGE || end == nullptr || *end != '\0')
                {
                    diagnostics.error("E050", at(lineNumber, start),
                                      "invalid floating-point literal");
                    return false;
                }
                token.kind = Token::Kind::Float;
                token.floatBits = std::bit_cast<std::uint32_t>(static_cast<float>(value));
                token.floatBits64 = std::bit_cast<std::uint64_t>(value);
                tokens.push_back(std::move(token));
                continue;
            }

            errno = 0;
            char *end = nullptr;
            const std::string digits(line.substr(start, index - start));
            const unsigned long long value = std::strtoull(digits.c_str(), &end, 10);
            if (errno == ERANGE || end == nullptr || *end != '\0')
            {
                diagnostics.error("E050", at(lineNumber, start), "invalid integer literal");
                return false;
            }
            token.kind = Token::Kind::Integer;
            token.intValue = static_cast<std::uint64_t>(value);
            tokens.push_back(std::move(token));
            continue;
        }

        // Identifiers and keywords.
        if ((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || c == '_' || c == '$')
        {
            Token token;
            token.kind = Token::Kind::Identifier;
            token.column = static_cast<int>(index) + 1;
            const std::size_t start = index;
            while (index < line.size() && isIdentChar(line[index]))
                ++index;
            token.text.assign(line.substr(start, index - start));
            tokens.push_back(std::move(token));
            continue;
        }

        // Single-character punctuation.
        static constexpr std::string_view PUNCT = "()[]{}<>,=:*!$#.?+-";
        if (PUNCT.find(c) != std::string_view::npos)
        {
            Token token;
            token.kind = Token::Kind::Punct;
            token.column = static_cast<int>(index) + 1;
            token.text.assign(1, c);
            tokens.push_back(std::move(token));
            ++index;
            continue;
        }

        diagnostics.error("E050", at(lineNumber, index),
                          std::string("unexpected character '") + c + "'");
        return false;
    }
    return true;
}
