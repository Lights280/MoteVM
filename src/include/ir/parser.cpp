// Textual LLVM-IR subset parser. It intentionally accepts the shapes clang
// emits for a 32-bit target and skips metadata, attributes and other details
// that do not influence lowering. Unsupported constructs are reported rather
// than guessed.

#include "ir/ir.hpp"

#include <algorithm>
#include <bit>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <map>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "ir/lexer.hpp"

namespace
{
    using IR::Type;
    using IR::TypeKind;
    using IR::TypePtr;
    using IR::Value;

    struct Cursor
    {
        const std::vector<IR::Token> *tokens = nullptr;
        std::size_t index = 0;

        static const IR::Token &empty()
        {
            static const IR::Token token;
            return token;
        }

        bool atEnd() const { return tokens == nullptr || index >= tokens->size(); }

        const IR::Token &peek(std::size_t ahead = 0) const
        {
            if (tokens == nullptr || index + ahead >= tokens->size())
                return empty();
            return (*tokens)[index + ahead];
        }

        void advance() { ++index; }

        bool isPunct(char c) const
        {
            const IR::Token &token = peek();
            return !atEnd() && token.kind == IR::Token::Kind::Punct &&
                   token.text.size() == 1 && token.text[0] == c;
        }

        bool acceptPunct(char c)
        {
            if (!isPunct(c))
                return false;
            ++index;
            return true;
        }

        bool isWord(std::string_view word) const
        {
            const IR::Token &token = peek();
            return !atEnd() && token.kind == IR::Token::Kind::Identifier &&
                   token.text == word;
        }

        bool acceptWord(std::string_view word)
        {
            if (!isWord(word))
                return false;
            ++index;
            return true;
        }
    };

    std::string lowerAscii(std::string_view text)
    {
        std::string out(text);
        for (char &c : out)
            if (c >= 'A' && c <= 'Z')
                c = static_cast<char>(c - 'A' + 'a');
        return out;
    }

    std::string_view trimView(std::string_view text)
    {
        std::size_t begin = 0;
        std::size_t end = text.size();
        while (begin < end && (text[begin] == ' ' || text[begin] == '\t' || text[begin] == '\r'))
            ++begin;
        while (end > begin && (text[end - 1] == ' ' || text[end - 1] == '\t' ||
                               text[end - 1] == '\r'))
            --end;
        return text.substr(begin, end - begin);
    }

    // Removes a ';' comment while respecting quoted strings.
    std::string stripComment(std::string_view line)
    {
        bool quoted = false;
        bool escaped = false;
        for (std::size_t i = 0; i < line.size(); ++i)
        {
            const char c = line[i];
            if (quoted)
            {
                if (escaped)
                    escaped = false;
                else if (c == '\\')
                    escaped = true;
                else if (c == '"')
                    quoted = false;
                continue;
            }
            if (c == '"')
            {
                quoted = true;
                continue;
            }
            if (c == ';')
                return std::string(line.substr(0, i));
        }
        return std::string(line);
    }

    bool isDigit(char c) { return c >= '0' && c <= '9'; }

    bool isAllDigits(std::string_view text)
    {
        if (text.empty())
            return false;
        for (char c : text)
            if (!isDigit(c))
                return false;
        return true;
    }

    TypePtr makeType(TypeKind kind)
    {
        auto type = std::make_shared<Type>();
        type->kind = kind;
        return type;
    }

    bool isTypeStart(const IR::Token &token)
    {
        if (token.kind == IR::Token::Kind::Local)
            return true;
        if (token.kind == IR::Token::Kind::Punct)
        {
            if (token.text.size() != 1)
                return false;
            return token.text[0] == '[' || token.text[0] == '{' || token.text[0] == '<';
        }
        if (token.kind != IR::Token::Kind::Identifier)
            return false;
        const std::string_view word = token.text;
        if (word == "void" || word == "float" || word == "double" || word == "ptr" ||
            word == "label" || word == "metadata" || word == "token" ||
            word == "opaque" || word == "half" || word == "bfloat" ||
            word == "fp128" || word == "x86_fp80" || word == "ppc_fp128")
            return true;
        return word.size() >= 2 && word[0] == 'i' && isAllDigits(word.substr(1));
    }

    bool isValueStartWord(std::string_view word)
    {
        return word == "null" || word == "undef" || word == "poison" ||
               word == "zeroinitializer" || word == "true" || word == "false" ||
               word == "getelementptr" || word == "blockaddress" || word == "none" ||
               word == "ptrtoint" || word == "inttoptr" || word == "bitcast" ||
               word == "addrspacecast" || word == "trunc" || word == "zext" ||
               word == "sext" || word == "fptrunc" || word == "fpext" ||
               word == "uitofp" || word == "sitofp" || word == "fptoui" ||
               word == "fptosi" || word == "extractelement" || word == "insertelement" ||
               word == "shufflevector" || word == "extractvalue" ||
               word == "insertvalue";
    }

    bool isAttrNumberWord(std::string_view word)
    {
        return word == "align" || word == "dereferenceable" ||
               word == "dereferenceable_or_null" || word == "count" ||
               word == "vscale_range" || word == "allocsize";
    }

    // Attributes that change the calling convention. Silently dropping them
    // would misread an ABI we do not implement.
    bool isUnsupportedAbiAttribute(std::string_view word)
    {
        return word == "sret" || word == "byval" || word == "byref" ||
               word == "inalloca" || word == "preallocated" ||
               word == "swifterror" || word == "swiftself" || word == "swiftasync";
    }

    bool isFlagWord(std::string_view word)
    {
        return word == "nsw" || word == "nuw" || word == "exact" ||
               word == "inbounds" || word == "nusw" || word == "inrange" ||
               word == "fast" || word == "nnan" || word == "ninf" ||
               word == "nsz" || word == "arcp" || word == "contract" ||
               word == "afn" || word == "reassoc" || word == "volatile" ||
               word == "atomic";
    }

    class Parser
    {
    public:
        Parser(IR::Module &module, TOOL::Diagnostics &diagnostics)
            : module_(module), diagnostics_(diagnostics)
        {
        }

        bool run(std::span<const byte> source);

    private:
        IR::Module &module_;
        TOOL::Diagnostics &diagnostics_;
        std::vector<std::string> lines_;
        std::map<std::string, TypePtr> namedTypes_;
        std::map<unsigned, TypePtr> intTypes_;
        TypePtr pointerType_;
        TypePtr i1Type_;
        std::size_t lineIndex_ = 0;
        int lineNumber_ = 1;
        int valueDepth_ = 0;
        bool failed_ = false;

        TOOL::SourcePosition position(const IR::Token &token) const
        {
            return TOOL::SourcePosition{lineNumber_, token.column};
        }

        TOOL::SourcePosition here(const Cursor &cursor) const
        {
            if (cursor.atEnd())
                return TOOL::SourcePosition{lineNumber_, 1};
            return position(cursor.peek());
        }

        bool fail(const Cursor &cursor, std::string_view code, std::string message)
        {
            diagnostics_.error(std::string(code), here(cursor), std::move(message));
            failed_ = true;
            return false;
        }

        TypePtr makeInt(unsigned bits)
        {
            auto found = intTypes_.find(bits);
            if (found != intTypes_.end())
                return found->second;
            TypePtr type = makeType(TypeKind::Int);
            type->bits = bits;
            intTypes_.emplace(bits, type);
            return type;
        }

        TypePtr makePointer(const TypePtr &element = nullptr)
        {
            if (element == nullptr && pointerType_ != nullptr)
                return pointerType_;
            TypePtr type = makeType(TypeKind::Pointer);
            type->element = element;
            if (element == nullptr && pointerType_ == nullptr)
                pointerType_ = type;
            return type;
        }

        TypePtr makeVoid() { return makeType(TypeKind::Void); }

        TypePtr parseType(Cursor &cursor, int depth);
        bool parseValue(Cursor &cursor, const TypePtr &expected, Value &out);
        bool parseAggregate(Cursor &cursor, const TypePtr &expected, Value &out);
        bool parseConstantGep(Cursor &cursor, Value &out);
        bool parseConstantCast(Cursor &cursor, Value &out);
        void skipBalanced(Cursor &cursor, char open, char close);
        void skipAttrsUntilType(Cursor &cursor);
        void skipAttrs(Cursor &cursor);
        void skipMetadataValue(Cursor &cursor);
        void skipTrailingMetadata(Cursor &cursor);

        bool parseTypeDefinitions(const std::string &line);
        bool parseTopLevel(const std::string &line);
        bool parseFunctionHeader(Cursor &cursor, IR::Function &function, bool definition);
        bool parseFunctionBody(IR::Function &function);
        bool parseStatement(const std::vector<IR::Token> &tokens, IR::Function &function,
                            bool &haveBlock, IR::BasicBlock *&block);
        bool parseInstruction(Cursor &cursor, IR::Function &function, IR::Instruction &out);
        bool parseGlobal(Cursor &cursor);
        bool parseDatalayout(Cursor &cursor);
        bool parseSourceFilename(Cursor &cursor);

        std::string logicalLine();
        std::string currentText() const;
        bool tokenize(const std::string &text, std::vector<IR::Token> &tokens);
        void recordType(IR::Function &function, const IR::Instruction &instruction);
    };

    // --- type parsing -------------------------------------------------------

    TypePtr Parser::parseType(Cursor &cursor, int depth)
    {
        if (depth > IR::MAX_TYPE_DEPTH)
        {
            fail(cursor, "E051", "type nesting is too deep");
            return nullptr;
        }
        if (cursor.atEnd())
        {
            fail(cursor, "E050", "expected a type");
            return nullptr;
        }

        TypePtr type;
        const IR::Token &token = cursor.peek();
        if (token.kind == IR::Token::Kind::Local)
        {
            const auto found = namedTypes_.find(token.text);
            if (found == namedTypes_.end())
            {
                fail(cursor, "E051", "unknown named type '%" + token.text + "'");
                return nullptr;
            }
            type = found->second;
            cursor.advance();
        }
        else if (token.kind == IR::Token::Kind::Punct && token.text == "[")
        {
            cursor.advance();
            if (cursor.atEnd() || cursor.peek().kind != IR::Token::Kind::Integer)
            {
                fail(cursor, "E050", "array length expected");
                return nullptr;
            }
            const std::uint64_t count = cursor.peek().intValue;
            cursor.advance();
            if (!cursor.acceptWord("x"))
            {
                fail(cursor, "E050", "expected 'x' in array type");
                return nullptr;
            }
            TypePtr element = parseType(cursor, depth + 1);
            if (element == nullptr)
                return nullptr;
            if (!cursor.acceptPunct(']'))
            {
                fail(cursor, "E050", "expected ']' after array type");
                return nullptr;
            }
            type = makeType(TypeKind::Array);
            type->count = count;
            type->element = std::move(element);
        }
        else if (token.kind == IR::Token::Kind::Punct && token.text == "{")
        {
            cursor.advance();
            type = makeType(TypeKind::Struct);
            while (!cursor.atEnd() && !cursor.isPunct('}'))
            {
                TypePtr field = parseType(cursor, depth + 1);
                if (field == nullptr)
                    return nullptr;
                type->fields.push_back(std::move(field));
                if (!cursor.acceptPunct(','))
                    break;
            }
            if (!cursor.acceptPunct('}'))
            {
                fail(cursor, "E050", "expected '}' after struct type");
                return nullptr;
            }
        }
        else if (token.kind == IR::Token::Kind::Punct && token.text == "<")
        {
            cursor.advance();
            if (cursor.acceptPunct('{'))
            {
                type = makeType(TypeKind::Struct);
                type->packed = true;
                while (!cursor.atEnd() && !cursor.isPunct('}'))
                {
                    TypePtr field = parseType(cursor, depth + 1);
                    if (field == nullptr)
                        return nullptr;
                    type->fields.push_back(std::move(field));
                    if (!cursor.acceptPunct(','))
                        break;
                }
                if (!cursor.acceptPunct('}') || !cursor.acceptPunct('>'))
                {
                    fail(cursor, "E050", "expected '}>' after packed struct type");
                    return nullptr;
                }
            }
            else
            {
                if (cursor.atEnd() || cursor.peek().kind != IR::Token::Kind::Integer)
                {
                    fail(cursor, "E050", "vector length expected");
                    return nullptr;
                }
                const std::uint64_t count = cursor.peek().intValue;
                cursor.advance();
                if (!cursor.acceptWord("x"))
                {
                    fail(cursor, "E050", "expected 'x' in vector type");
                    return nullptr;
                }
                TypePtr element = parseType(cursor, depth + 1);
                if (element == nullptr)
                    return nullptr;
                if (!cursor.acceptPunct('>'))
                {
                    fail(cursor, "E050", "expected '>' after vector type");
                    return nullptr;
                }
                type = makeType(TypeKind::Vector);
                type->count = count;
                type->element = std::move(element);
            }
        }
        else if (token.kind == IR::Token::Kind::Identifier)
        {
            const std::string &word = token.text;
            if (word == "void")
            {
                type = makeVoid();
            }
            else if (word == "float")
            {
                type = makeType(TypeKind::Float);
                type->bits = 32;
            }
            else if (word == "double")
            {
                type = makeType(TypeKind::Double);
                type->bits = 64;
            }
            else if (word == "half" || word == "bfloat" || word == "fp128" ||
                     word == "x86_fp80" || word == "ppc_fp128")
            {
                fail(cursor, "E051",
                     "floating-point type '" + word +
                         "' is not supported (only float and double)");
                return nullptr;
            }
            else if (word == "ptr")
            {
                type = makePointer();
            }
            else if (word == "label")
            {
                type = makeType(TypeKind::Label);
            }
            else if (word == "metadata")
            {
                type = makeType(TypeKind::Metadata);
            }
            else if (word == "opaque")
            {
                type = makeType(TypeKind::Opaque);
            }
            else if (word == "token")
            {
                fail(cursor, "E051", "token types are not supported");
                return nullptr;
            }
            else if (word.size() >= 2 && word[0] == 'i' &&
                     isAllDigits(std::string_view(word).substr(1)))
            {
                const unsigned bits =
                    static_cast<unsigned>(std::strtoul(word.c_str() + 1, nullptr, 10));
                type = makeInt(bits);
            }
            else
            {
                fail(cursor, "E050", "expected a type, found '" + word + "'");
                return nullptr;
            }
            cursor.advance();
        }
        else
        {
            fail(cursor, "E050", "expected a type");
            return nullptr;
        }

        // Postfix function and pointer types.
        for (;;)
        {
            if (cursor.acceptPunct('('))
            {
                TypePtr function = makeType(TypeKind::Function);
                function->result = type;
                if (!cursor.isPunct(')'))
                {
                    for (;;)
                    {
                        if (cursor.isPunct('.'))
                        {
                            if (cursor.peek(1).kind == IR::Token::Kind::Punct &&
                                cursor.peek(1).text == "." &&
                                cursor.peek(2).kind == IR::Token::Kind::Punct &&
                                cursor.peek(2).text == ".")
                            {
                                cursor.advance();
                                cursor.advance();
                                cursor.advance();
                                function->vararg = true;
                            }
                            else
                            {
                                fail(cursor, "E050", "malformed '...'");
                                return nullptr;
                            }
                            break;
                        }
                        TypePtr parameter = parseType(cursor, depth + 1);
                        if (parameter == nullptr)
                            return nullptr;
                        function->parameters.push_back(std::move(parameter));
                        if (!cursor.acceptPunct(','))
                            break;
                    }
                }
                if (!cursor.acceptPunct(')'))
                {
                    fail(cursor, "E050", "expected ')' after function type");
                    return nullptr;
                }
                type = std::move(function);
                continue;
            }
            if (cursor.acceptWord("addrspace"))
            {
                if (!cursor.acceptPunct('('))
                {
                    fail(cursor, "E050", "expected '(' after addrspace");
                    return nullptr;
                }
                if (cursor.atEnd() || cursor.peek().kind != IR::Token::Kind::Integer)
                {
                    fail(cursor, "E050", "expected an address space number");
                    return nullptr;
                }
                const std::uint64_t space = cursor.peek().intValue;
                cursor.advance();
                if (!cursor.acceptPunct(')'))
                {
                    fail(cursor, "E050", "expected ')' after addrspace");
                    return nullptr;
                }
                if (space != 0)
                {
                    fail(cursor, "E051", "only the default address space is supported");
                    return nullptr;
                }
                continue;
            }
            if (cursor.acceptPunct('*'))
            {
                TypePtr pointer = makeType(TypeKind::Pointer);
                pointer->element = type;
                type = std::move(pointer);
                continue;
            }
            break;
        }
        return type;
    }

    // --- attribute / metadata skipping -------------------------------------

    void Parser::skipBalanced(Cursor &cursor, char open, char close)
    {
        if (!cursor.acceptPunct(open))
            return;
        int depth = 1;
        while (!cursor.atEnd() && depth > 0)
        {
            if (cursor.isPunct(open))
                ++depth;
            else if (cursor.isPunct(close))
                --depth;
            cursor.advance();
        }
    }

    void Parser::skipAttrsUntilType(Cursor &cursor)
    {
        for (;;)
        {
            if (cursor.atEnd())
                return;
            if (cursor.isPunct('#'))
            {
                cursor.advance();
                if (!cursor.atEnd())
                    cursor.advance();
                continue;
            }
            const IR::Token &token = cursor.peek();
            if (token.kind != IR::Token::Kind::Identifier || isTypeStart(token))
                return;
            if (isValueStartWord(token.text))
                return;
            const std::string word = lowerAscii(token.text);
            if (isUnsupportedAbiAttribute(word))
            {
                diagnostics_.error("E051", position(token),
                                   "parameter attribute '" + word + "' is not supported");
                failed_ = true;
                cursor.advance();
                if (cursor.isPunct('('))
                    skipBalanced(cursor, '(', ')');
                return;
            }
            cursor.advance();
            if (cursor.isPunct('('))
            {
                skipBalanced(cursor, '(', ')');
                continue;
            }
            if (isAttrNumberWord(word) && !cursor.atEnd() &&
                cursor.peek().kind == IR::Token::Kind::Integer)
                cursor.advance();
        }
    }

    void Parser::skipAttrs(Cursor &cursor)
    {
        for (;;)
        {
            if (cursor.atEnd())
                return;
            if (cursor.isPunct('#'))
            {
                cursor.advance();
                if (!cursor.atEnd())
                    cursor.advance();
                continue;
            }
            const IR::Token &token = cursor.peek();
            if (token.kind != IR::Token::Kind::Identifier)
                return;
            if (isValueStartWord(token.text))
                return;
            const std::string word = lowerAscii(token.text);
            if (isUnsupportedAbiAttribute(word))
            {
                diagnostics_.error("E051", position(token),
                                   "parameter attribute '" + word + "' is not supported");
                failed_ = true;
                cursor.advance();
                if (cursor.isPunct('('))
                    skipBalanced(cursor, '(', ')');
                return;
            }
            cursor.advance();
            if (cursor.isPunct('('))
            {
                skipBalanced(cursor, '(', ')');
                continue;
            }
            if (isAttrNumberWord(word) && !cursor.atEnd() &&
                cursor.peek().kind == IR::Token::Kind::Integer)
                cursor.advance();
        }
    }

    void Parser::skipMetadataValue(Cursor &cursor)
    {
        int depth = 0;
        while (!cursor.atEnd())
        {
            if (depth == 0 && (cursor.isPunct(',') || cursor.isPunct(')')))
                return;
            if (cursor.isPunct('(') || cursor.isPunct('[') || cursor.isPunct('{'))
                ++depth;
            else if (cursor.isPunct(')') || cursor.isPunct(']') || cursor.isPunct('}'))
                --depth;
            cursor.advance();
        }
    }

    void Parser::skipTrailingMetadata(Cursor &cursor)
    {
        if (cursor.atEnd())
            return;
        if (cursor.isPunct('!'))
        {
            cursor.index = cursor.tokens->size();
            return;
        }
        if (cursor.isPunct(',') && cursor.peek(1).kind == IR::Token::Kind::Punct &&
            cursor.peek(1).text == "!")
            cursor.index = cursor.tokens->size();
    }

    // --- values -------------------------------------------------------------

    bool Parser::parseValue(Cursor &cursor, const TypePtr &expected, Value &out)
    {
        struct DepthGuard
        {
            int &depth;
            explicit DepthGuard(int &value) : depth(value) { ++depth; }
            ~DepthGuard() { --depth; }
        } guard(valueDepth_);
        if (valueDepth_ > IR::MAX_TYPE_DEPTH)
            return fail(cursor, "E050", "constant nesting is too deep");
        if (cursor.atEnd())
            return fail(cursor, "E050", "expected a value");
        const IR::Token &token = cursor.peek();
        out.position = position(token);

        switch (token.kind)
        {
        case IR::Token::Kind::Local:
            out.kind = Value::Kind::Local;
            out.name = token.text;
            cursor.advance();
            return true;
        case IR::Token::Kind::Global:
            out.kind = Value::Kind::Global;
            out.name = token.text;
            cursor.advance();
            return true;
        case IR::Token::Kind::Integer:
            cursor.advance();
            if (expected != nullptr && expected->kind == TypeKind::Double)
            {
                out.kind = Value::Kind::Float;
                if (token.hex)
                {
                    out.floatBits64 = token.negative
                                          ? static_cast<std::uint64_t>(
                                                ~token.intValue + 1ull)
                                          : token.intValue;
                }
                else
                {
                    double value = static_cast<double>(token.intValue);
                    if (token.negative)
                        value = -value;
                    out.floatBits64 = std::bit_cast<std::uint64_t>(value);
                }
            }
            else if (expected != nullptr && expected->kind == TypeKind::Float)
            {
                out.kind = Value::Kind::Float;
                double value = 0.0;
                if (token.hex)
                    value = std::bit_cast<double>(token.intValue);
                else
                    value = static_cast<double>(token.intValue);
                if (token.negative)
                    value = -value;
                out.floatBits = std::bit_cast<std::uint32_t>(static_cast<float>(value));
                out.floatBits64 = std::bit_cast<std::uint64_t>(value);
            }
            else
            {
                out.kind = Value::Kind::Int;
                out.intBits = token.negative
                                  ? static_cast<std::uint64_t>(~token.intValue + 1ull)
                                  : token.intValue;
            }
            return true;
        case IR::Token::Kind::Float:
            out.kind = Value::Kind::Float;
            out.floatBits = token.floatBits;
            out.floatBits64 = token.floatBits64;
            cursor.advance();
            return true;
        case IR::Token::Kind::String:
            out.kind = Value::Kind::String;
            out.bytes = token.bytes;
            cursor.advance();
            return true;
        case IR::Token::Kind::Identifier:
        {
            const std::string &word = token.text;
            if (word == "true" || word == "false")
            {
                out.kind = Value::Kind::Int;
                out.intBits = word == "true" ? 1u : 0u;
                cursor.advance();
                return true;
            }
            if (word == "null")
            {
                out.kind = Value::Kind::Null;
                cursor.advance();
                return true;
            }
            if (word == "undef" || word == "poison")
            {
                out.kind = Value::Kind::Undef;
                cursor.advance();
                return true;
            }
            if (word == "zeroinitializer")
            {
                out.kind = Value::Kind::Zero;
                cursor.advance();
                return true;
            }
            if (word == "getelementptr")
                return parseConstantGep(cursor, out);
            if (word == "ptrtoint" || word == "inttoptr" || word == "bitcast")
                return parseConstantCast(cursor, out);
            return fail(cursor, "E051", "unsupported constant '" + word + "'");
        }
        case IR::Token::Kind::Punct:
            if (token.text == "[" || token.text == "{" || token.text == "<")
                return parseAggregate(cursor, expected, out);
            break;
        default:
            break;
        }
        return fail(cursor, "E050", "expected a value");
    }

    bool Parser::parseAggregate(Cursor &cursor, const TypePtr &expected, Value &out)
    {
        out.kind = Value::Kind::Aggregate;
        const char open = cursor.peek().text[0];
        cursor.advance();

        bool packedClose = false;
        char close = ']';
        if (open == '[')
            close = ']';
        else if (open == '{')
            close = '}';
        else // '<'
        {
            if (cursor.acceptPunct('{'))
                packedClose = true;
            close = '>';
        }

        std::size_t field = 0;
        while (!cursor.atEnd())
        {
            if (packedClose && cursor.isPunct('}'))
                break;
            if (!packedClose && cursor.isPunct(close))
                break;

            if (isTypeStart(cursor.peek()))
            {
                TypePtr elementType = parseType(cursor, 0);
                if (elementType == nullptr)
                    return false;
            }

            TypePtr wanted;
            if (expected != nullptr)
            {
                if (expected->kind == TypeKind::Array)
                    wanted = expected->element;
                else if (expected->kind == TypeKind::Struct &&
                         field < expected->fields.size())
                    wanted = expected->fields[field];
                else if (expected->kind == TypeKind::Vector)
                    wanted = expected->element;
            }

            Value element;
            if (!parseValue(cursor, wanted, element))
                return false;
            out.elements.push_back(std::move(element));
            ++field;
            if (!cursor.acceptPunct(','))
                break;
        }

        if (packedClose)
        {
            if (!cursor.acceptPunct('}') || !cursor.acceptPunct('>'))
                return fail(cursor, "E050", "expected '}>' after packed aggregate");
        }
        else if (!cursor.acceptPunct(close))
        {
            return fail(cursor, "E050", "expected the end of an aggregate constant");
        }
        return true;
    }

    bool Parser::parseConstantGep(Cursor &cursor, Value &out)
    {
        cursor.advance(); // getelementptr
        while (cursor.peek().kind == IR::Token::Kind::Identifier &&
               (cursor.peek().text == "inbounds" || cursor.peek().text == "nuw" ||
                cursor.peek().text == "nusw" || cursor.peek().text == "inrange"))
            cursor.advance();

        if (!cursor.acceptPunct('('))
            return fail(cursor, "E050", "expected '(' in constant getelementptr");
        TypePtr source = parseType(cursor, 0);
        if (source == nullptr)
            return false;
        if (!cursor.acceptPunct(','))
            return fail(cursor, "E050", "expected ',' after getelementptr type");

        TypePtr baseType = parseType(cursor, 0);
        if (baseType == nullptr)
            return false;
        Value base;
        if (!parseValue(cursor, baseType, base))
            return false;

        out.kind = Value::Kind::Gep;
        out.sourceType = std::move(source);
        if (base.kind == Value::Kind::Global)
        {
            out.hasBaseGlobal = true;
            out.baseGlobal = base.name;
        }
        else if (base.kind == Value::Kind::Null)
        {
            out.hasBaseGlobal = false;
        }
        else
        {
            return fail(cursor, "E056",
                        "constant getelementptr base must be a global or null");
        }

        while (cursor.acceptPunct(','))
        {
            TypePtr indexType = parseType(cursor, 0);
            if (indexType == nullptr)
                return false;
            Value index;
            if (!parseValue(cursor, indexType, index))
                return false;
            if (index.kind != Value::Kind::Int && index.kind != Value::Kind::Zero)
                return fail(cursor, "E056",
                            "constant getelementptr index must be constant");
            out.indices.push_back(std::move(index));
        }
        if (!cursor.acceptPunct(')'))
            return fail(cursor, "E050", "expected ')' after constant getelementptr");
        return true;
    }

    bool Parser::parseConstantCast(Cursor &cursor, Value &out)
    {
        const std::string op = cursor.peek().text;
        cursor.advance(); // ptrtoint / inttoptr / bitcast
        if (!cursor.acceptPunct('('))
            return fail(cursor, "E050", "expected '(' in a constant cast");
        TypePtr source = parseType(cursor, 0);
        if (source == nullptr)
            return false;
        Value inner;
        if (!parseValue(cursor, source, inner))
            return false;
        if (!cursor.acceptWord("to"))
            return fail(cursor, "E050", "expected 'to' in a constant cast");
        TypePtr target = parseType(cursor, 0);
        if (target == nullptr)
            return false;
        if (!cursor.acceptPunct(')'))
            return fail(cursor, "E050", "expected ')' after a constant cast");

        const IR::DataLayout &dl = module_.dataLayout;
        if (op == "ptrtoint")
        {
            if (source->kind != TypeKind::Pointer || target->kind != TypeKind::Int ||
                target->bits != dl.pointerBits)
                return fail(cursor, "E051",
                            "constant ptrtoint width does not match the pointer layout");
        }
        else if (op == "inttoptr")
        {
            if (source->kind != TypeKind::Int || source->bits != dl.pointerBits ||
                target->kind != TypeKind::Pointer)
                return fail(cursor, "E051",
                            "constant inttoptr width does not match the pointer layout");
        }
        else if (op == "bitcast")
        {
            const auto scalar = [](const TypePtr &type) {
                return type != nullptr &&
                       (type->kind == TypeKind::Int || type->kind == TypeKind::Float ||
                        type->kind == TypeKind::Double ||
                        type->kind == TypeKind::Pointer);
            };
            const qword sourceSize = IR::sizeOf(source, dl);
            if (!scalar(source) || !scalar(target) || sourceSize == 0 ||
                sourceSize != IR::sizeOf(target, dl))
                return fail(cursor, "E051",
                            "constant bitcast requires equal scalar widths");
        }

        out = std::move(inner);
        return true;
    }

    // --- functions ----------------------------------------------------------

    bool Parser::parseFunctionHeader(Cursor &cursor, IR::Function &function, bool definition)
    {
        function.position = here(cursor);
        cursor.advance(); // define / declare

        while (!cursor.atEnd())
        {
            if (cursor.isPunct('#'))
            {
                cursor.advance();
                if (!cursor.atEnd())
                    cursor.advance();
                continue;
            }
            const IR::Token &token = cursor.peek();
            if (token.kind == IR::Token::Kind::Identifier && !isTypeStart(token))
            {
                const std::string word = lowerAscii(token.text);
                if (word == "internal" || word == "private")
                    function.internalLinkage = true;
                cursor.advance();
                if (cursor.isPunct('('))
                    skipBalanced(cursor, '(', ')');
                else if (isAttrNumberWord(word) && !cursor.atEnd() &&
                         cursor.peek().kind == IR::Token::Kind::Integer)
                    cursor.advance();
                continue;
            }
            break;
        }

        TypePtr returnType = parseType(cursor, 0);
        if (returnType == nullptr)
            return false;
        function.returnType = returnType->kind == TypeKind::Function ? returnType->result
                                                                     : returnType;
        if (returnType->kind == TypeKind::Function)
            function.vararg = returnType->vararg;

        if (!cursor.atEnd() && cursor.peek().kind == IR::Token::Kind::Global)
        {
            function.name = cursor.peek().text;
            cursor.advance();
        }
        else
        {
            return fail(cursor, "E050", "expected a function name");
        }

        if (!cursor.acceptPunct('('))
            return fail(cursor, "E050", "expected '(' after the function name");

        int unnamed = 0;
        while (!cursor.atEnd() && !cursor.isPunct(')'))
        {
            if (cursor.isPunct('.'))
            {
                if (cursor.peek(1).kind == IR::Token::Kind::Punct &&
                    cursor.peek(1).text == "." && cursor.peek(2).kind == IR::Token::Kind::Punct &&
                    cursor.peek(2).text == ".")
                {
                    cursor.advance();
                    cursor.advance();
                    cursor.advance();
                    function.vararg = true;
                    break;
                }
                return fail(cursor, "E050", "malformed '...'");
            }

            const TOOL::SourcePosition parameterPosition = here(cursor);
            TypePtr parameterType = parseType(cursor, 0);
            if (parameterType == nullptr)
                return false;
            skipAttrs(cursor);
            IR::Parameter parameter;
            parameter.type = std::move(parameterType);
            parameter.position = parameterPosition;
            if (!cursor.atEnd() && cursor.peek().kind == IR::Token::Kind::Local)
            {
                parameter.name = cursor.peek().text;
                cursor.advance();
            }
            else
            {
                parameter.name = "arg" + std::to_string(unnamed);
            }
            ++unnamed;
            function.parameters.push_back(std::move(parameter));
            if (!cursor.acceptPunct(','))
                break;
        }

        if (!cursor.acceptPunct(')'))
            return fail(cursor, "E050", "expected ')' after the parameter list");

        function.isDeclaration = !definition;
        return true;
    }

    bool Parser::parseFunctionBody(IR::Function &function)
    {
        bool haveBlock = false;
        IR::BasicBlock *block = nullptr;
        while (lineIndex_ < lines_.size())
        {
            const std::string raw = stripComment(lines_[lineIndex_]);
            const std::string_view trimmed = trimView(raw);
            if (trimmed == "}")
            {
                ++lineIndex_;
                break;
            }
            if (trimmed.empty() || trimmed == "{")
            {
                ++lineIndex_;
                continue;
            }

            const std::string statement = logicalLine();
            std::vector<IR::Token> tokens;
            if (!tokenize(statement, tokens))
                return false;
            if (tokens.empty())
                continue;
            if (!parseStatement(tokens, function, haveBlock, block))
                return false;
        }
        if (lineIndex_ >= lines_.size() && (lines_.empty() || trimView(stripComment(lines_.back())) != "}"))
            return fail(Cursor{}, "E050", "function body is missing '}'");

        for (const IR::BasicBlock &item : function.blocks)
        {
            if (item.instructions.empty())
                return fail(Cursor{}, "E050", "basic block is empty");
            const IR::Instruction &last = item.instructions.back();
            if (last.op != IR::Instruction::Op::Ret && last.op != IR::Instruction::Op::Br &&
                last.op != IR::Instruction::Op::Switch &&
                last.op != IR::Instruction::Op::Unreachable)
                return fail(Cursor{}, "E050",
                            "basic block must end in ret, br, switch or unreachable");
        }
        return true;
    }

    bool Parser::parseStatement(const std::vector<IR::Token> &tokens, IR::Function &function,
                                bool &haveBlock, IR::BasicBlock *&block)
    {
        Cursor cursor;
        cursor.tokens = &tokens;

        bool label = false;
        std::string labelName;
        if (tokens.size() >= 2 && tokens[1].kind == IR::Token::Kind::Punct &&
            tokens[1].text == ":")
        {
            if (tokens[0].kind == IR::Token::Kind::Identifier ||
                tokens[0].kind == IR::Token::Kind::Integer)
            {
                labelName = tokens[0].kind == IR::Token::Kind::Integer
                                ? std::to_string(tokens[0].intValue)
                                : tokens[0].text;
                label = true;
            }
            else if (tokens[0].kind == IR::Token::Kind::String)
            {
                labelName = tokens[0].bytes;
                label = true;
            }
            else if (tokens[0].kind == IR::Token::Kind::Local)
            {
                labelName = tokens[0].text;
                label = true;
            }
        }

        if (label)
        {
            for (const IR::BasicBlock &existing : function.blocks)
                if (existing.name == labelName)
                    return fail(cursor, "E053", "duplicate basic block label '" + labelName + "'");
            IR::BasicBlock created;
            created.name = labelName;
            created.position = position(tokens[0]);
            function.blocks.push_back(std::move(created));
            block = &function.blocks.back();
            haveBlock = true;
            cursor.index = 2;
            if (cursor.atEnd())
                return true;
        }
        else if (!haveBlock)
        {
            // An unlabeled entry block takes the next unnamed slot after any
            // unnamed (%N) parameters, e.g. %1 when the first argument is %0.
            int slot = 0;
            for (const IR::Parameter &parameter : function.parameters)
                if (!parameter.name.empty() && isAllDigits(parameter.name))
                    slot = std::max(slot, std::atoi(parameter.name.c_str()) + 1);
            IR::BasicBlock created;
            created.name = std::to_string(slot);
            created.position = position(tokens[0]);
            function.blocks.push_back(std::move(created));
            block = &function.blocks.back();
            haveBlock = true;
        }

        IR::Instruction instruction;
        if (!parseInstruction(cursor, function, instruction))
            return false;
        block->instructions.push_back(std::move(instruction));
        recordType(function, block->instructions.back());
        return true;
    }

    void Parser::recordType(IR::Function &function, const IR::Instruction &instruction)
    {
        if (instruction.result.empty())
            return;
        TypePtr type;
        switch (instruction.op)
        {
        case IR::Instruction::Op::Alloca:
        case IR::Instruction::Op::GetElementPtr:
            type = makePointer();
            break;
        case IR::Instruction::Op::ICmp:
        case IR::Instruction::Op::FCmp:
            type = makeInt(1);
            break;
        case IR::Instruction::Op::Trunc:
        case IR::Instruction::Op::ZExt:
        case IR::Instruction::Op::SExt:
        case IR::Instruction::Op::BitCast:
        case IR::Instruction::Op::PtrToInt:
        case IR::Instruction::Op::IntToPtr:
        case IR::Instruction::Op::SIToFP:
        case IR::Instruction::Op::FPToSI:
            type = instruction.resultType;
            break;
        default:
            type = instruction.type;
            break;
        }
        if (type != nullptr)
            function.localTypes[instruction.result] = std::move(type);
    }

    bool Parser::parseInstruction(Cursor &cursor, IR::Function &function,
                                  IR::Instruction &out)
    {
        (void)function;
        out.position = here(cursor);
        if (cursor.peek().kind == IR::Token::Kind::Local &&
            cursor.peek(1).kind == IR::Token::Kind::Punct && cursor.peek(1).text == "=")
        {
            out.result = cursor.peek().text;
            cursor.advance();
            cursor.advance();
        }

        while (cursor.isWord("tail") || cursor.isWord("musttail") || cursor.isWord("notail"))
            cursor.advance();

        if (cursor.atEnd() || cursor.peek().kind != IR::Token::Kind::Identifier)
            return fail(cursor, "E050", "expected an instruction opcode");
        const std::string opcode = cursor.peek().text;
        cursor.advance();

        auto readTypedValue = [&](TypePtr &type, Value &value) -> bool {
            type = parseType(cursor, 0);
            if (type == nullptr)
                return false;
            skipAttrs(cursor);
            return parseValue(cursor, type, value);
        };

        auto readPointerValue = [&](Value &value) -> bool {
            TypePtr pointerType = parseType(cursor, 0);
            if (pointerType == nullptr)
                return false;
            return parseValue(cursor, pointerType, value);
        };

        auto rejectResult = [&](bool voidOp) -> bool {
            if (voidOp && !out.result.empty())
                return fail(cursor, "E050", "instruction does not produce a value");
            return true;
        };

        if (opcode == "alloca")
        {
            while (cursor.isWord("inalloca") || cursor.isWord("swifterror"))
                cursor.advance();
            TypePtr allocated = parseType(cursor, 0);
            if (allocated == nullptr)
                return false;
            out.op = IR::Instruction::Op::Alloca;
            out.type = allocated;
            if (cursor.acceptPunct(','))
            {
                if (cursor.isWord("align"))
                {
                    cursor.advance();
                    if (!cursor.atEnd())
                        cursor.advance();
                }
                else
                {
                    TypePtr countType = parseType(cursor, 0);
                    if (countType == nullptr)
                        return false;
                    if (countType->kind == TypeKind::Int && countType->bits > 32)
                        return fail(cursor, "E051",
                                    "alloca element counts wider than 32 bits are not supported");
                    Value count;
                    if (!parseValue(cursor, countType, count))
                        return false;
                    out.operands.push_back(std::move(count));
                    if (cursor.acceptPunct(','))
                    {
                        if (!cursor.acceptWord("align"))
                            return fail(cursor, "E050", "expected 'align'");
                        if (!cursor.atEnd())
                            cursor.advance();
                    }
                }
            }
        }
        else if (opcode == "load")
        {
            while (cursor.isWord("volatile"))
                cursor.advance();
            if (cursor.isWord("atomic"))
                return fail(cursor, "E051", "atomic load is not supported");
            TypePtr type = parseType(cursor, 0);
            if (type == nullptr)
                return false;
            if (!cursor.acceptPunct(','))
                return fail(cursor, "E050", "expected ',' after load type");
            Value pointer;
            if (!readPointerValue(pointer))
                return false;
            if (cursor.acceptPunct(','))
            {
                if (!cursor.acceptWord("align"))
                    return fail(cursor, "E050", "expected 'align'");
                if (!cursor.atEnd())
                    cursor.advance();
            }
            out.op = IR::Instruction::Op::Load;
            out.type = std::move(type);
            out.operands.push_back(std::move(pointer));
        }
        else if (opcode == "store")
        {
            while (cursor.isWord("volatile"))
                cursor.advance();
            if (cursor.isWord("atomic"))
                return fail(cursor, "E051", "atomic store is not supported");
            TypePtr type = parseType(cursor, 0);
            if (type == nullptr)
                return false;
            Value value;
            if (!parseValue(cursor, type, value))
                return false;
            if (!cursor.acceptPunct(','))
                return fail(cursor, "E050", "expected ',' after store value");
            Value pointer;
            if (!readPointerValue(pointer))
                return false;
            if (cursor.acceptPunct(','))
            {
                if (!cursor.acceptWord("align"))
                    return fail(cursor, "E050", "expected 'align'");
                if (!cursor.atEnd())
                    cursor.advance();
            }
            if (!rejectResult(true))
                return false;
            out.op = IR::Instruction::Op::Store;
            out.type = std::move(type);
            out.operands.push_back(std::move(value));
            out.operands.push_back(std::move(pointer));
        }
        else if (opcode == "getelementptr")
        {
            while (cursor.isWord("inbounds") || cursor.isWord("nuw") ||
                   cursor.isWord("nusw"))
                cursor.advance();
            if (cursor.isWord("inrange"))
                return fail(cursor, "E051", "inrange getelementptr is not supported");
            TypePtr source = parseType(cursor, 0);
            if (source == nullptr)
                return false;
            if (!cursor.acceptPunct(','))
                return fail(cursor, "E050", "expected ',' after getelementptr type");
            Value base;
            if (!readPointerValue(base))
                return false;
            out.op = IR::Instruction::Op::GetElementPtr;
            out.type = std::move(source);
            out.operands.push_back(std::move(base));
            while (cursor.acceptPunct(','))
            {
                TypePtr indexType = parseType(cursor, 0);
                if (indexType == nullptr)
                    return false;
                Value index;
                if (!parseValue(cursor, indexType, index))
                    return false;
                out.indexTypes.push_back(std::move(indexType));
                out.operands.push_back(std::move(index));
            }
        }
        else if (opcode == "add" || opcode == "sub" || opcode == "mul" ||
                 opcode == "sdiv" || opcode == "udiv" || opcode == "srem" ||
                 opcode == "urem" || opcode == "and" || opcode == "or" ||
                 opcode == "xor" || opcode == "shl" || opcode == "lshr" ||
                 opcode == "ashr")
        {
            while (cursor.peek().kind == IR::Token::Kind::Identifier &&
                   isFlagWord(cursor.peek().text))
                cursor.advance();
            TypePtr type = nullptr;
            Value left;
            if (!readTypedValue(type, left))
                return false;
            if (!cursor.acceptPunct(','))
                return fail(cursor, "E050", "expected ',' between operands");
            Value right;
            if (!parseValue(cursor, type, right))
                return false;

            if (opcode == "add")
                out.op = IR::Instruction::Op::Add;
            else if (opcode == "sub")
                out.op = IR::Instruction::Op::Sub;
            else if (opcode == "mul")
                out.op = IR::Instruction::Op::Mul;
            else if (opcode == "sdiv")
                out.op = IR::Instruction::Op::SDiv;
            else if (opcode == "udiv")
                out.op = IR::Instruction::Op::UDiv;
            else if (opcode == "srem")
                out.op = IR::Instruction::Op::SRem;
            else if (opcode == "urem")
                out.op = IR::Instruction::Op::URem;
            else if (opcode == "and")
                out.op = IR::Instruction::Op::And;
            else if (opcode == "or")
                out.op = IR::Instruction::Op::Or;
            else if (opcode == "xor")
                out.op = IR::Instruction::Op::Xor;
            else if (opcode == "shl")
                out.op = IR::Instruction::Op::Shl;
            else if (opcode == "lshr")
                out.op = IR::Instruction::Op::LShr;
            else
                out.op = IR::Instruction::Op::AShr;
            out.type = std::move(type);
            out.operands.push_back(std::move(left));
            out.operands.push_back(std::move(right));
        }
        else if (opcode == "fadd" || opcode == "fsub" || opcode == "fmul" ||
                 opcode == "fdiv")
        {
            while (cursor.peek().kind == IR::Token::Kind::Identifier &&
                   isFlagWord(cursor.peek().text))
                cursor.advance();
            TypePtr type = nullptr;
            Value left;
            if (!readTypedValue(type, left))
                return false;
            if (!cursor.acceptPunct(','))
                return fail(cursor, "E050", "expected ',' between operands");
            Value right;
            if (!parseValue(cursor, type, right))
                return false;
            if (opcode == "fadd")
                out.op = IR::Instruction::Op::FAdd;
            else if (opcode == "fsub")
                out.op = IR::Instruction::Op::FSub;
            else if (opcode == "fmul")
                out.op = IR::Instruction::Op::FMul;
            else
                out.op = IR::Instruction::Op::FDiv;
            out.type = std::move(type);
            out.operands.push_back(std::move(left));
            out.operands.push_back(std::move(right));
        }
        else if (opcode == "fneg")
        {
            while (cursor.peek().kind == IR::Token::Kind::Identifier &&
                   isFlagWord(cursor.peek().text))
                cursor.advance();
            TypePtr type = nullptr;
            Value value;
            if (!readTypedValue(type, value))
                return false;
            out.op = IR::Instruction::Op::FNeg;
            out.type = std::move(type);
            out.operands.push_back(std::move(value));
        }
        else if (opcode == "icmp" || opcode == "fcmp")
        {
            if (cursor.atEnd() || cursor.peek().kind != IR::Token::Kind::Identifier)
                return fail(cursor, "E050", "expected a comparison predicate");
            out.predicate = cursor.peek().text;
            cursor.advance();
            TypePtr type = nullptr;
            Value left;
            if (!readTypedValue(type, left))
                return false;
            if (!cursor.acceptPunct(','))
                return fail(cursor, "E050", "expected ',' between operands");
            Value right;
            if (!parseValue(cursor, type, right))
                return false;
            out.op = opcode == "icmp" ? IR::Instruction::Op::ICmp
                                       : IR::Instruction::Op::FCmp;
            out.type = std::move(type);
            out.operands.push_back(std::move(left));
            out.operands.push_back(std::move(right));
        }
        else if (opcode == "trunc" || opcode == "zext" || opcode == "sext" ||
                 opcode == "bitcast" || opcode == "ptrtoint" ||
                 opcode == "inttoptr" || opcode == "sitofp" ||
                 opcode == "uitofp" || opcode == "fptosi" || opcode == "fptoui" ||
                 opcode == "fpext" || opcode == "fptrunc")
        {
            while (cursor.peek().kind == IR::Token::Kind::Identifier &&
                   (isFlagWord(cursor.peek().text) || cursor.peek().text == "nneg"))
                cursor.advance();
            TypePtr source = nullptr;
            Value value;
            if (!readTypedValue(source, value))
                return false;
            if (!cursor.acceptWord("to"))
                return fail(cursor, "E050", "expected 'to' in a conversion");
            TypePtr target = parseType(cursor, 0);
            if (target == nullptr)
                return false;
            if (opcode == "trunc")
                out.op = IR::Instruction::Op::Trunc;
            else if (opcode == "zext")
                out.op = IR::Instruction::Op::ZExt;
            else if (opcode == "sext")
                out.op = IR::Instruction::Op::SExt;
            else if (opcode == "bitcast")
                out.op = IR::Instruction::Op::BitCast;
            else if (opcode == "ptrtoint")
                out.op = IR::Instruction::Op::PtrToInt;
            else if (opcode == "inttoptr")
                out.op = IR::Instruction::Op::IntToPtr;
            else if (opcode == "sitofp")
                out.op = IR::Instruction::Op::SIToFP;
            else if (opcode == "uitofp")
                out.op = IR::Instruction::Op::UIToFP;
            else if (opcode == "fptosi")
                out.op = IR::Instruction::Op::FPToSI;
            else if (opcode == "fptoui")
                out.op = IR::Instruction::Op::FPToUI;
            else if (opcode == "fpext")
                out.op = IR::Instruction::Op::FPExt;
            else if (opcode == "fptrunc")
                out.op = IR::Instruction::Op::FPTrunc;
            else
                return fail(cursor, "E051", "unsupported conversion '" + opcode + "'");
            out.type = std::move(source);
            out.resultType = std::move(target);
            out.operands.push_back(std::move(value));
        }
        else if (opcode == "phi")
        {
            TypePtr type = parseType(cursor, 0);
            if (type == nullptr)
                return false;
            for (;;)
            {
                if (!cursor.acceptPunct('['))
                    return fail(cursor, "E050", "expected '[' in phi");
                Value value;
                if (!parseValue(cursor, type, value))
                    return false;
                if (!cursor.acceptPunct(','))
                    return fail(cursor, "E050", "expected ',' in phi");
                if (cursor.atEnd() || cursor.peek().kind != IR::Token::Kind::Local)
                    return fail(cursor, "E050", "expected a block label in phi");
                IR::Incoming incoming;
                incoming.value = std::move(value);
                incoming.block = cursor.peek().text;
                cursor.advance();
                if (!cursor.acceptPunct(']'))
                    return fail(cursor, "E050", "expected ']' after phi entry");
                out.incoming.push_back(std::move(incoming));
                if (!cursor.acceptPunct(','))
                    break;
            }
            out.op = IR::Instruction::Op::Phi;
            out.type = std::move(type);
        }
        else if (opcode == "select")
        {
            while (cursor.peek().kind == IR::Token::Kind::Identifier &&
                   isFlagWord(cursor.peek().text))
                cursor.advance();
            TypePtr conditionType = nullptr;
            Value condition;
            if (!readTypedValue(conditionType, condition))
                return false;
            if (!cursor.acceptPunct(','))
                return fail(cursor, "E050", "expected ',' in select");
            TypePtr trueType = parseType(cursor, 0);
            if (trueType == nullptr)
                return false;
            Value whenTrue;
            if (!parseValue(cursor, trueType, whenTrue))
                return false;
            if (!cursor.acceptPunct(','))
                return fail(cursor, "E050", "expected ',' in select");
            TypePtr falseType = parseType(cursor, 0);
            if (falseType == nullptr)
                return false;
            Value whenFalse;
            if (!parseValue(cursor, falseType, whenFalse))
                return false;
            out.op = IR::Instruction::Op::Select;
            out.type = std::move(trueType);
            out.operands.push_back(std::move(condition));
            out.operands.push_back(std::move(whenTrue));
            out.operands.push_back(std::move(whenFalse));
        }
        else if (opcode == "call")
        {
            while (!cursor.atEnd() && cursor.peek().kind == IR::Token::Kind::Identifier &&
                   !isTypeStart(cursor.peek()))
            {
                const std::string word = lowerAscii(cursor.peek().text);
                cursor.advance();
                if (cursor.isPunct('(') && word != "call")
                    skipBalanced(cursor, '(', ')');
            }
            TypePtr returnType = parseType(cursor, 0);
            if (returnType == nullptr)
                return false;
            if (returnType->kind == TypeKind::Function)
            {
                out.callVararg = returnType->vararg;
                returnType = returnType->result;
            }
            if (!cursor.atEnd() && cursor.peek().kind == IR::Token::Kind::Global)
            {
                out.callee = cursor.peek().text;
                cursor.advance();
            }
            else if (!cursor.atEnd() && cursor.peek().kind == IR::Token::Kind::Local)
            {
                out.callIndirect = true;
                cursor.advance();
            }
            else
            {
                return fail(cursor, "E050", "expected a call target");
            }
            if (!cursor.acceptPunct('('))
                return fail(cursor, "E050", "expected '(' after the call target");

            while (!cursor.atEnd() && !cursor.isPunct(')'))
            {
                skipAttrsUntilType(cursor);
                TypePtr argumentType = parseType(cursor, 0);
                if (argumentType == nullptr)
                    return false;
                if (argumentType->kind == TypeKind::Metadata)
                {
                    skipMetadataValue(cursor);
                }
                else
                {
                    skipAttrs(cursor);
                    Value argument;
                    if (!parseValue(cursor, argumentType, argument))
                        return false;
                    out.operandTypes.push_back(argumentType);
                    out.operands.push_back(std::move(argument));
                }
                if (!cursor.acceptPunct(','))
                    break;
            }
            if (!cursor.acceptPunct(')'))
                return fail(cursor, "E050", "expected ')' after call arguments");
            skipAttrs(cursor);
            out.op = IR::Instruction::Op::Call;
            out.type = std::move(returnType);
        }
        else if (opcode == "ret")
        {
            if (cursor.acceptWord("void"))
            {
                out.op = IR::Instruction::Op::Ret;
                out.type = makeVoid();
            }
            else
            {
                TypePtr type = nullptr;
                Value value;
                if (!readTypedValue(type, value))
                    return false;
                out.op = IR::Instruction::Op::Ret;
                out.type = std::move(type);
                out.operands.push_back(std::move(value));
            }
            if (!rejectResult(true))
                return false;
        }
        else if (opcode == "br")
        {
            if (cursor.acceptWord("label"))
            {
                if (cursor.atEnd() || cursor.peek().kind != IR::Token::Kind::Local)
                    return fail(cursor, "E050", "expected a block label");
                out.labels.push_back(cursor.peek().text);
                cursor.advance();
            }
            else
            {
                TypePtr conditionType = nullptr;
                Value condition;
                if (!readTypedValue(conditionType, condition))
                    return false;
                if (!cursor.acceptPunct(','))
                    return fail(cursor, "E050", "expected ',' in br");
                if (!cursor.acceptWord("label"))
                    return fail(cursor, "E050", "expected 'label' in br");
                if (cursor.atEnd() || cursor.peek().kind != IR::Token::Kind::Local)
                    return fail(cursor, "E050", "expected a true block label");
                out.labels.push_back(cursor.peek().text);
                cursor.advance();
                if (!cursor.acceptPunct(','))
                    return fail(cursor, "E050", "expected ',' in br");
                if (!cursor.acceptWord("label"))
                    return fail(cursor, "E050", "expected 'label' in br");
                if (cursor.atEnd() || cursor.peek().kind != IR::Token::Kind::Local)
                    return fail(cursor, "E050", "expected a false block label");
                out.labels.push_back(cursor.peek().text);
                cursor.advance();
                out.type = std::move(conditionType);
                out.operands.push_back(std::move(condition));
            }
            if (!rejectResult(true))
                return false;
            out.op = IR::Instruction::Op::Br;
        }
        else if (opcode == "switch")
        {
            TypePtr type = nullptr;
            Value value;
            if (!readTypedValue(type, value))
                return false;
            if (!cursor.acceptPunct(','))
                return fail(cursor, "E050", "expected ',' in switch");
            if (!cursor.acceptWord("label"))
                return fail(cursor, "E050", "expected 'label' in switch");
            if (cursor.atEnd() || cursor.peek().kind != IR::Token::Kind::Local)
                return fail(cursor, "E050", "expected the default block label");
            out.defaultLabel = cursor.peek().text;
            cursor.advance();
            cursor.acceptPunct(',');
            if (!cursor.acceptPunct('['))
                return fail(cursor, "E050", "expected '[' before switch cases");
            while (!cursor.atEnd() && !cursor.isPunct(']'))
            {
                TypePtr caseType = parseType(cursor, 0);
                if (caseType == nullptr)
                    return false;
                Value caseValue;
                if (!parseValue(cursor, caseType, caseValue))
                    return false;
                if (!cursor.acceptPunct(','))
                    return fail(cursor, "E050", "expected ',' in switch case");
                if (!cursor.acceptWord("label"))
                    return fail(cursor, "E050", "expected 'label' in switch case");
                if (cursor.atEnd() || cursor.peek().kind != IR::Token::Kind::Local)
                    return fail(cursor, "E050", "expected a switch case label");
                const std::string target = cursor.peek().text;
                cursor.advance();
                out.cases.emplace_back(std::move(caseValue), target);
                cursor.acceptPunct(',');
            }
            if (!cursor.acceptPunct(']'))
                return fail(cursor, "E050", "expected ']' after switch cases");
            if (!rejectResult(true))
                return false;
            out.op = IR::Instruction::Op::Switch;
            out.type = std::move(type);
            out.operands.push_back(std::move(value));
        }
        else if (opcode == "unreachable")
        {
            if (!rejectResult(true))
                return false;
            out.op = IR::Instruction::Op::Unreachable;
        }
        else if (opcode == "freeze")
        {
            TypePtr type = nullptr;
            Value value;
            if (!readTypedValue(type, value))
                return false;
            out.op = IR::Instruction::Op::Freeze;
            out.type = std::move(type);
            out.operands.push_back(std::move(value));
        }
        else
        {
            out.op = IR::Instruction::Op::Unsupported;
            out.unsupported = opcode;
            diagnostics_.error("E051", out.position,
                               "unsupported instruction '" + opcode + "'");
            failed_ = true;
            return true;
        }

        if (!out.result.empty() && out.type != nullptr && out.type->kind == TypeKind::Void)
            return fail(cursor, "E050", "instruction does not produce a value");
        skipTrailingMetadata(cursor);
        return true;
    }

    bool Parser::parseGlobal(Cursor &cursor)
    {
        const TOOL::SourcePosition globalPosition = here(cursor);
        const std::string name = cursor.peek().text;
        cursor.advance();
        if (!cursor.acceptPunct('='))
            return fail(cursor, "E050", "expected '=' in a global definition");

        if (name == "llvm.used" || name == "llvm.compiler.used")
            return true;
        if (name == "llvm.global_ctors" || name == "llvm.global_dtors")
            return fail(cursor, "E051",
                        "global constructors/destructors are not supported");
        if (name.rfind("llvm.", 0) == 0)
            return fail(cursor, "E051", "unsupported llvm.* global '@" + name + "'");

        bool isConstant = false;
        bool external = false;
        bool threadLocal = false;
        bool nonzeroAddressSpace = false;
        while (!cursor.atEnd())
        {
            const IR::Token &token = cursor.peek();
            if (token.kind == IR::Token::Kind::Identifier)
            {
                const std::string word = lowerAscii(token.text);
                if (word == "global" || word == "constant")
                {
                    isConstant = word == "constant";
                    cursor.advance();
                    break;
                }
                if (word == "external")
                    external = true;
                if (word == "thread_local")
                    threadLocal = true;
                if (word == "addrspace")
                {
                    cursor.advance();
                    if (cursor.acceptPunct('('))
                    {
                        if (!cursor.atEnd() && cursor.peek().kind == IR::Token::Kind::Integer)
                        {
                            nonzeroAddressSpace = cursor.peek().intValue != 0;
                            cursor.advance();
                        }
                        if (!cursor.acceptPunct(')'))
                            return fail(cursor, "E050", "expected ')' after addrspace");
                    }
                    continue;
                }
                cursor.advance();
                if (cursor.isPunct('('))
                    skipBalanced(cursor, '(', ')');
                continue;
            }
            if (cursor.isPunct('#'))
            {
                cursor.advance();
                if (!cursor.atEnd())
                    cursor.advance();
                continue;
            }
            break;
        }

        if (threadLocal)
            return fail(cursor, "E051", "thread-local globals are not supported");
        if (nonzeroAddressSpace)
            return fail(cursor, "E051", "non-zero address spaces are not supported");
        if (external)
            return true; // declaration only

        TypePtr type = parseType(cursor, 0);
        if (type == nullptr)
            return false;
        Value initializer;
        if (!parseValue(cursor, type, initializer))
            return false;

        IR::Global global;
        global.name = name;
        global.type = std::move(type);
        global.initializer = std::move(initializer);
        global.isConstant = isConstant;
        global.position = globalPosition;
        module_.globals.push_back(std::move(global));
        return true;
    }

    bool Parser::parseDatalayout(Cursor &cursor)
    {
        cursor.advance(); // target
        if (!cursor.acceptWord("datalayout"))
        {
            // target triple: ignore.
            return true;
        }
        if (!cursor.acceptPunct('='))
            return fail(cursor, "E050", "expected '=' after datalayout");
        if (cursor.atEnd() || cursor.peek().kind != IR::Token::Kind::String)
            return fail(cursor, "E050", "expected a datalayout string");
        const std::string &layout = cursor.peek().bytes;
        cursor.advance();

        IR::DataLayout parsed;
        const auto alignFromBits = [](std::string_view text, unsigned &bytes) -> bool {
            if (text.empty() || !isAllDigits(text))
                return false;
            const unsigned bits =
                static_cast<unsigned>(std::strtoul(std::string(text).c_str(), nullptr, 10));
            if (bits == 0 || bits % 8 != 0 || bits > 64)
                return false;
            bytes = bits / 8;
            return true;
        };

        std::size_t start = 0;
        while (start <= layout.size())
        {
            std::size_t end = layout.find('-', start);
            if (end == std::string::npos)
                end = layout.size();
            const std::string_view component(layout.data() + start, end - start);
            if (component.rfind("p:", 0) == 0 || component.rfind("p0:", 0) == 0)
            {
                const std::string_view rest = component.substr(component.find(':') + 1);
                const std::size_t sep = rest.find(':');
                const std::string_view sizeText = rest.substr(0, sep);
                unsigned sizeBytes = 0;
                if (!alignFromBits(sizeText, sizeBytes) ||
                    (sizeBytes != 4 && sizeBytes != 8))
                    return fail(cursor, "E050",
                                "MoteVM supports only 32-bit or 64-bit pointers");
                unsigned pointerAlign = sizeBytes;
                if (sep != std::string_view::npos &&
                    !alignFromBits(rest.substr(sep + 1), pointerAlign))
                    return fail(cursor, "E050", "invalid pointer alignment in datalayout");
                parsed.pointerBits = sizeBytes * 8;
                parsed.pointerAlign = pointerAlign;
            }
            else if (component.rfind("i64:", 0) == 0)
            {
                unsigned alignment = 0;
                if (!alignFromBits(component.substr(4), alignment))
                    return fail(cursor, "E050", "invalid i64 alignment in datalayout");
                parsed.i64Align = alignment;
            }
            else if (component.rfind("f64:", 0) == 0)
            {
                unsigned alignment = 0;
                if (!alignFromBits(component.substr(4), alignment))
                    return fail(cursor, "E050", "invalid f64 alignment in datalayout");
                parsed.f64Align = alignment;
            }
            if (end == layout.size())
                break;
            start = end + 1;
        }

        if (module_.hasDataLayout && !(module_.dataLayout == parsed))
            return fail(cursor, "E050", "conflicting target datalayout declarations");
        module_.dataLayout = parsed;
        module_.hasDataLayout = true;
        return true;
    }

    bool Parser::parseSourceFilename(Cursor &cursor)
    {
        cursor.advance(); // source_filename
        if (!cursor.acceptPunct('='))
            return fail(cursor, "E050", "expected '=' after source_filename");
        if (cursor.atEnd() || cursor.peek().kind != IR::Token::Kind::String)
            return fail(cursor, "E050", "expected a source filename string");
        module_.sourceName = cursor.peek().bytes;
        cursor.advance();
        return true;
    }

    bool Parser::parseTypeDefinitions(const std::string &line)
    {
        std::vector<IR::Token> tokens;
        if (!tokenize(line, tokens))
            return false;
        if (tokens.size() < 4 || tokens[0].kind != IR::Token::Kind::Local ||
            tokens[1].kind != IR::Token::Kind::Punct || tokens[1].text != "=" ||
            tokens[2].kind != IR::Token::Kind::Identifier || tokens[2].text != "type")
            return true;

        Cursor cursor;
        cursor.tokens = &tokens;
        cursor.index = 3;

        // Temporarily treat the current line as the diagnostic line.
        const int savedLine = lineNumber_;
        lineNumber_ = static_cast<int>(lineIndex_ + 1);
        TypePtr type = parseType(cursor, 0);
        lineNumber_ = savedLine;
        if (type == nullptr)
            return false;
        namedTypes_[tokens[0].text] = std::move(type);
        return true;
    }

    bool Parser::parseTopLevel(const std::string &line)
    {
        std::vector<IR::Token> tokens;
        if (!tokenize(line, tokens))
            return false;
        if (tokens.empty())
            return true;

        Cursor cursor;
        cursor.tokens = &tokens;

        const IR::Token &first = tokens[0];
        if (first.kind == IR::Token::Kind::Local)
            return true; // type definition (already parsed)

        if (first.kind == IR::Token::Kind::Punct &&
            (first.text == "!" || first.text == "$" || first.text == "#"))
            return true; // metadata / comdat / attribute references

        if (first.kind == IR::Token::Kind::Identifier)
        {
            const std::string &word = first.text;
            if (word == "source_filename")
                return parseSourceFilename(cursor);
            if (word == "target")
                return parseDatalayout(cursor);
            if (word == "attributes" || word == "uselistorder" ||
                word == "uselistorder_bb")
                return true;
            if (word == "module")
                return fail(cursor, "E051", "inline assembly modules are not supported");
            if (word == "declare")
            {
                IR::Function function;
                if (!parseFunctionHeader(cursor, function, false))
                    return false;
                module_.functions.push_back(std::move(function));
                return true;
            }
            if (word == "define")
            {
                IR::Function function;
                if (!parseFunctionHeader(cursor, function, true))
                    return false;
                for (const IR::Parameter &parameter : function.parameters)
                    function.localTypes[parameter.name] = parameter.type;
                if (!parseFunctionBody(function))
                    return false;
                module_.functions.push_back(std::move(function));
                return true;
            }
            return fail(cursor, "E051", "unsupported top-level construct '" + word + "'");
        }

        if (first.kind == IR::Token::Kind::Global)
            return parseGlobal(cursor);

        return fail(cursor, "E050", "unexpected token at the top level");
    }

    // --- line handling ------------------------------------------------------

    std::string Parser::currentText() const
    {
        if (lineIndex_ >= lines_.size())
            return std::string();
        return std::string(trimView(stripComment(lines_[lineIndex_])));
    }

    std::string Parser::logicalLine()
    {
        if (lineIndex_ >= lines_.size())
            return std::string();
        const std::size_t startLine = lineIndex_;
        std::string joined = stripComment(lines_[lineIndex_]);
        auto depthOf = [](std::string_view text) {
            int depth = 0;
            bool quoted = false;
            for (char c : text)
            {
                if (c == '"')
                    quoted = !quoted;
                if (quoted)
                    continue;
                if (c == '(' || c == '[')
                    ++depth;
                else if (c == ')' || c == ']')
                    --depth;
            }
            return depth;
        };
        int depth = depthOf(joined);
        ++lineIndex_;
        while (depth > 0 && lineIndex_ < lines_.size())
        {
            const std::string next = stripComment(lines_[lineIndex_]);
            joined += "\n";
            joined += next;
            depth += depthOf(next);
            if (depth < 0)
                depth = 0;
            ++lineIndex_;
        }
        lineNumber_ = static_cast<int>(startLine + 1);
        return joined;
    }

    bool Parser::tokenize(const std::string &text, std::vector<IR::Token> &tokens)
    {
        // A joined statement keeps the first line's diagnostics line number.
        std::size_t offset = 0;
        while (offset <= text.size())
        {
            const std::size_t end = text.find('\n', offset);
            const std::string_view part =
                end == std::string::npos ? std::string_view(text).substr(offset)
                                         : std::string_view(text).substr(offset, end - offset);
            std::vector<IR::Token> lineTokens;
            if (!IR::tokenizeLine(part, lineNumber_, lineTokens, diagnostics_))
            {
                failed_ = true;
                return false;
            }
            tokens.insert(tokens.end(), std::make_move_iterator(lineTokens.begin()),
                          std::make_move_iterator(lineTokens.end()));
            if (end == std::string::npos)
                break;
            offset = end + 1;
        }
        return true;
    }

    // --- entry point --------------------------------------------------------

    bool Parser::run(std::span<const byte> source)
    {
        if (source.size() > IR::MAX_SOURCE_BYTES)
        {
            diagnostics_.error("E050", TOOL::SourcePosition{1, 1},
                               "input exceeds the 64 MiB limit");
            return false;
        }

        // Split into lines; tolerate LF and CRLF.
        std::string text(reinterpret_cast<const char *>(source.data()), source.size());
        std::size_t start = 0;
        while (start <= text.size())
        {
            const std::size_t end = text.find('\n', start);
            std::string line = end == std::string::npos
                                   ? text.substr(start)
                                   : text.substr(start, end - start);
            if (!line.empty() && line.back() == '\r')
                line.pop_back();
            lines_.push_back(std::move(line));
            if (end == std::string::npos)
                break;
            start = end + 1;
        }

        // Pass 1: named type definitions.
        lineIndex_ = 0;
        while (lineIndex_ < lines_.size())
        {
            const std::string raw = std::string(trimView(stripComment(lines_[lineIndex_])));
            if (!raw.empty() && raw[0] == '%')
            {
                if (!parseTypeDefinitions(raw))
                    return false;
            }
            ++lineIndex_;
        }

        // Pass 2: everything else.
        lineIndex_ = 0;
        while (lineIndex_ < lines_.size())
        {
            const std::string raw = std::string(trimView(stripComment(lines_[lineIndex_])));
            if (raw.empty())
            {
                ++lineIndex_;
                continue;
            }
            if (raw[0] == '%')
            {
                ++lineIndex_;
                continue; // type definition handled in pass 1
            }
            const std::string statement = logicalLine();
            if (statement.empty() || trimView(statement).empty())
                continue;
            if (!parseTopLevel(statement))
                return false;
        }
        return !failed_;
    }
}

bool IR::parse(std::span<const byte> source, IR::Module &module, TOOL::Diagnostics &diagnostics)
{
    Parser parser(module, diagnostics);
    return parser.run(source);
}
