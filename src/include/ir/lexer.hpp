#pragma once
// Line-oriented tokenizer for textual LLVM IR. LLVM prints one instruction or
// declaration per line (switch case lists are the exception and are joined by
// the parser), so the lexer works on one logical line at a time.

#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

#include "common/diagnostics.hpp"

namespace IR
{
    struct Token
    {
        enum class Kind
        {
            End,
            Global,     // @name (text without '@')
            Local,      // %name (text without '%')
            Identifier, // keywords, attribute names, predicates
            Integer,    // decimal or 0x hex; sign folded into intValue
            Float,      // decimal/exponent float; floatBits is binary32
            String,     // c"..." payload
            Punct       // single punctuation character in text
        };

        Kind kind = Kind::End;
        std::string text;
        std::uint64_t intValue = 0;
        std::uint32_t floatBits = 0;
        std::uint64_t floatBits64 = 0; // exact binary64 value of a decimal literal
        bool negative = false;
        bool hex = false;
        unsigned hexDigits = 0;
        std::string bytes;
        int column = 1;
    };

    // Tokenizes one line. Returns false and reports E050 on lexical errors.
    bool tokenizeLine(std::string_view line, int lineNumber, std::vector<Token> &tokens,
                      TOOL::Diagnostics &diagnostics);
}
