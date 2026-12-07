// Lowers the supported LLVM-IR subset to Mote Assembly text.
//
// Register discipline: r0-r15 carry call arguments (and are free scratch
// between calls), r13-r17 are lowering temporaries, and every SSA value gets
// one of r18-r255. CALL copies the caller's register window and only writes
// back the explicit destination, so SSA values above r15 survive calls.

#include "ir/ir.hpp"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <map>
#include <set>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "common/text.hpp"

namespace
{
    constexpr int TEMP0 = 16; // generic temporary
    constexpr int TEMP1 = 17; // constant / mask temporary
    constexpr int TEMP2 = 15; // shift amount / index temporary
    constexpr int TEMP3 = 14; // value or address temporary
    constexpr int TEMP4 = 13; // discarded result destination
    constexpr qword MAX_GLOBAL_BYTES = 16ull << 20;

    std::string lowerAscii(std::string_view text)
    {
        std::string out(text);
        for (char &c : out)
            if (c >= 'A' && c <= 'Z')
                c = static_cast<char>(c - 'A' + 'a');
        return out;
    }

    bool isIdentifierSegment(std::string_view text)
    {
        if (text.empty())
            return false;
        const char first = text[0];
        if (!((first >= 'a' && first <= 'z') || (first >= 'A' && first <= 'Z') ||
              first == '_'))
            return false;
        for (char c : text)
            if (!((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
                  (c >= '0' && c <= '9') || c == '_'))
                return false;
        return true;
    }

    bool validImportName(std::string_view name)
    {
        std::size_t start = 0;
        while (start <= name.size())
        {
            std::size_t end = name.find('.', start);
            if (end == std::string_view::npos)
                end = name.size();
            if (!isIdentifierSegment(name.substr(start, end - start)))
                return false;
            if (end == name.size())
                break;
            start = end + 1;
        }
        return true;
    }

    std::string sanitizeIdentifier(std::string_view name)
    {
        std::string out;
        out.reserve(name.size() + 1);
        for (char c : name)
        {
            const bool valid = (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
                               (c >= '0' && c <= '9') || c == '_';
            out.push_back(valid ? c : '_');
        }
        if (out.empty())
            out = "_";
        const char first = out[0];
        if (!((first >= 'a' && first <= 'z') || (first >= 'A' && first <= 'Z') ||
              first == '_'))
            out.insert(out.begin(), '_');
        const std::string lower = lowerAscii(out);
        if (lower == "auto" || lower == "const" || lower == "true" ||
            lower == "false" || lower == "null" || lower == "nan" || lower == "inf")
            out.insert(out.begin(), '_');
        return out;
    }

    bool isIntWidthSupported(unsigned bits)
    {
        return bits == 1 || bits == 8 || bits == 16 || bits == 32;
    }

    qword alignTo(qword value, qword alignment)
    {
        if (alignment <= 1)
            return value;
        const qword remainder = value % alignment;
        return remainder == 0 ? value : value + (alignment - remainder);
    }
}

bool IR::sameType(const TypePtr &left, const TypePtr &right)
{
    if (left == right)
        return true;
    if (left == nullptr || right == nullptr)
        return false;
    if (left->kind != right->kind)
        return false;
    switch (left->kind)
    {
    case TypeKind::Int:
        return left->bits == right->bits;
    case TypeKind::Float:
    case TypeKind::Double:
    case TypeKind::Void:
    case TypeKind::Label:
    case TypeKind::Metadata:
    case TypeKind::Opaque:
        return true;
    case TypeKind::Pointer:
        // Opaque pointers match any typed pointer; typed pointers compare
        // their pointee.
        if (left->element == nullptr || right->element == nullptr)
            return true;
        return sameType(left->element, right->element);
    case TypeKind::Array:
        return left->count == right->count && sameType(left->element, right->element);
    case TypeKind::Vector:
        return left->count == right->count && sameType(left->element, right->element);
    case TypeKind::Struct:
        if (left->packed != right->packed || left->fields.size() != right->fields.size())
            return false;
        for (std::size_t i = 0; i < left->fields.size(); ++i)
            if (!sameType(left->fields[i], right->fields[i]))
                return false;
        return true;
    case TypeKind::Function:
        if (left->vararg != right->vararg ||
            left->parameters.size() != right->parameters.size())
            return false;
        if (!sameType(left->result, right->result))
            return false;
        for (std::size_t i = 0; i < left->parameters.size(); ++i)
            if (!sameType(left->parameters[i], right->parameters[i]))
                return false;
        return true;
    }
    return false;
}

qword IR::alignOf(const TypePtr &type)
{
    if (type == nullptr)
        return 1;
    switch (type->kind)
    {
    case TypeKind::Int:
        if (type->bits <= 8)
            return 1;
        if (type->bits <= 16)
            return 2;
        if (type->bits <= 32)
            return 4;
        return 8;
    case TypeKind::Float:
        return 4;
    case TypeKind::Double:
        return 8;
    case TypeKind::Pointer:
        return 4;
    case TypeKind::Array:
        return alignOf(type->element);
    case TypeKind::Struct:
    {
        if (type->packed)
            return 1;
        qword alignment = 1;
        for (const TypePtr &field : type->fields)
            alignment = std::max(alignment, alignOf(field));
        return alignment;
    }
    default:
        return 1;
    }
}

qword IR::sizeOf(const TypePtr &type)
{
    if (type == nullptr)
        return 0;
    switch (type->kind)
    {
    case TypeKind::Int:
        if (type->bits <= 8)
            return 1;
        if (type->bits <= 16)
            return 2;
        if (type->bits <= 32)
            return 4;
        if (type->bits <= 64)
            return 8;
        return 0;
    case TypeKind::Float:
        return 4;
    case TypeKind::Double:
        return 8;
    case TypeKind::Pointer:
        return 4;
    case TypeKind::Array:
    {
        const qword element = sizeOf(type->element);
        if (element == 0 && type->count != 0)
            return 0;
        if (type->count != 0 && element > (~qword(0) / type->count))
            return 0;
        return element * type->count;
    }
    case TypeKind::Struct:
    {
        qword offset = 0;
        if (type->packed)
        {
            for (const TypePtr &field : type->fields)
            {
                const qword fieldSize = sizeOf(field);
                if (fieldSize == 0)
                    return 0;
                if (offset > ~qword(0) - fieldSize)
                    return 0;
                offset += fieldSize;
            }
            return offset;
        }
        for (const TypePtr &field : type->fields)
        {
            const qword fieldSize = sizeOf(field);
            const qword fieldAlign = alignOf(field);
            if (fieldSize == 0 || fieldAlign == 0)
                return 0;
            offset = alignTo(offset, fieldAlign);
            if (offset > ~qword(0) - fieldSize)
                return 0;
            offset += fieldSize;
        }
        return alignTo(offset, alignOf(type));
    }
    default:
        return 0;
    }
}

namespace
{
    class Lowerer
    {
    public:
        Lowerer(const IR::Module &module, const IR::Options &options,
                TOOL::Diagnostics &diagnostics)
            : module_(module), options_(options), diagnostics_(diagnostics)
        {
        }

        bool run(std::string &assembly);

    private:
        const IR::Module &module_;
        const IR::Options &options_;
        TOOL::Diagnostics &diagnostics_;

        std::string body_;
        std::string helpers_;
        std::map<std::string, int> globalIndex_;
        std::map<std::string, std::string> functionNames_;
        std::map<std::string, const IR::Function *> functions_;
        std::set<std::string> usedNames_;
        std::map<std::string, int> importIndex_;
        bool usesConstAddr_ = false;
        bool usesMemAlloc_ = false;
        std::string memcpyName_;
        std::string memsetName_;
        std::string memmoveName_;
        bool failed_ = false;

        // Per-function state.
        const IR::Function *function_ = nullptr;
        std::map<std::string, int> registers_;
        std::map<std::string, std::size_t> blockIndex_;
        int nextLabel_ = 0;

        bool fail(std::string_view code, TOOL::SourcePosition position, std::string message)
        {
            diagnostics_.error(std::string(code), position, std::move(message));
            failed_ = true;
            return false;
        }

        static std::string reg(int index) { return "r" + std::to_string(index); }

        void emit(std::string_view text)
        {
            body_ += "    ";
            body_ += text;
            body_ += "\n";
        }

        void emitLabel(std::string_view label)
        {
            body_ += label;
            body_ += ":\n";
        }

        std::string newLabel() { return ".Ltmp" + std::to_string(nextLabel_++); }

        int registerOf(const std::string &name, TOOL::SourcePosition position)
        {
            const auto found = registers_.find(name);
            if (found == registers_.end())
            {
                fail("E051", position, "value '%" + name + "' is not defined");
                return -1;
            }
            return found->second;
        }

        std::string uniqueName(std::string base)
        {
            if (usedNames_.insert(base).second)
                return base;
            for (int suffix = 2;; ++suffix)
            {
                const std::string candidate = base + "_" + std::to_string(suffix);
                if (usedNames_.insert(candidate).second)
                    return candidate;
            }
        }

        bool buildFunctionMap();
        bool validateFunctions();
        bool emitGlobals(std::string &constants);
        bool validateMemoryType(const IR::TypePtr &type, TOOL::SourcePosition position,
                                int depth);
        bool validateScalarType(const IR::TypePtr &type, TOOL::SourcePosition position,
                                std::string_view what);
        bool encodeValue(const IR::TypePtr &type, const IR::Value &value,
                         std::vector<byte> &out, int depth);
        bool structFieldOffset(const IR::TypePtr &structure, std::uint64_t index,
                               qword &offset, TOOL::SourcePosition position);

        bool lowerFunction(const IR::Function &function);
        bool validateOperands(const IR::Function &function);
        bool emitInstruction(const IR::Instruction &instruction, std::size_t blockIndex);
        bool emitEdgeCopies(std::size_t predecessor, const std::string &target);
        bool emitCall(const IR::Instruction &instruction, int destination);
        bool emitIntrinsic(const IR::Instruction &instruction, int destination);
        bool emitCallArguments(const std::vector<IR::Value> &arguments,
                               const std::vector<IR::TypePtr> &types);
        bool materializeValue(int destination, const IR::Value &value,
                              const IR::TypePtr &type);
        bool materializeGepAddress(int destination, const IR::Value &value);
        bool gepOffset(const IR::TypePtr &source, const std::vector<IR::Value> &indices,
                       qword &constant,
                       std::vector<std::pair<const IR::Value *, qword>> &dynamic,
                       TOOL::SourcePosition position);
        int operandRegister(const IR::Value &value, const IR::TypePtr &type, int scratch);
        void materialize(int destination, std::uint32_t bits);
        void maskToWidth(int destination, unsigned width);
        void signExtend(int destination, int source, unsigned width);
        void emitBinary(const IR::Instruction &instruction, int destination);
        void emitICmp(const IR::Instruction &instruction, int destination);
        void emitFCmp(const IR::Instruction &instruction, int destination);
        void emitConversion(const IR::Instruction &instruction, int destination);
        void emitLoad(const IR::Instruction &instruction, int destination);
        void emitStore(const IR::Instruction &instruction);
        void emitGetElementPtr(const IR::Instruction &instruction, int destination);
        void emitAlloca(const IR::Instruction &instruction, int destination);
        void emitSelect(const IR::Instruction &instruction, int destination);
        void emitBr(const IR::Instruction &instruction, std::size_t blockIndex);
        void emitSwitch(const IR::Instruction &instruction, std::size_t blockIndex);
        void emitRet(const IR::Instruction &instruction);

        bool registerImport(const std::string &name, int arity);
        std::string ensureMemcpy();
        std::string ensureMemset();
        std::string ensureMemmove();
        std::string moduleName() const;
        bool emitEntry(std::string &entryName);
        bool emitHelpers();
    };

    std::string Lowerer::moduleName() const
    {
        std::string name = options_.moduleName;
        if (name.empty())
            name = module_.sourceName;
        if (name.empty())
            return "moteir";
        const std::size_t slash = name.find_last_of("/\\");
        if (slash != std::string::npos)
            name = name.substr(slash + 1);
        if (name.empty())
            return "moteir";
        return name;
    }

    bool Lowerer::buildFunctionMap()
    {
        for (const IR::Function &function : module_.functions)
        {
            if (function.name.empty())
                return fail("E053", function.position, "function has no name");
            if (functions_.find(function.name) != functions_.end())
                return fail("E053", function.position,
                            "duplicate function '@" + function.name + "'");
            functions_[function.name] = &function;
            functionNames_[function.name] = uniqueName(sanitizeIdentifier(function.name));
        }
        return true;
    }

    bool Lowerer::validateScalarType(const IR::TypePtr &type, TOOL::SourcePosition position,
                                     std::string_view what)
    {
        if (type == nullptr)
            return fail("E059", position, "internal: missing type");
        if (type->kind == IR::TypeKind::Int)
        {
            if (!isIntWidthSupported(type->bits))
                return fail("E051", position,
                            "integer type i" + std::to_string(type->bits) +
                                " is not supported in " + std::string(what));
            return true;
        }
        if (type->kind == IR::TypeKind::Float)
            return true;
        if (type->kind == IR::TypeKind::Pointer)
        {
            if (module_.pointerBits != 32)
                return fail("E051", position, "only 32-bit pointers are supported");
            return true;
        }
        if (type->kind == IR::TypeKind::Void)
            return fail("E051", position, "void is not a value type");
        return fail("E051", position,
                    "unsupported type in " + std::string(what) +
                        " (only i1/i8/i16/i32, float and pointers are supported)");
    }

    bool Lowerer::validateMemoryType(const IR::TypePtr &type, TOOL::SourcePosition position,
                                     int depth)
    {
        if (type == nullptr || depth > IR::MAX_TYPE_DEPTH)
            return fail("E051", position, "unsupported or excessively nested type");
        switch (type->kind)
        {
        case IR::TypeKind::Int:
            if (!isIntWidthSupported(type->bits))
                return fail("E051", position,
                            "integer type i" + std::to_string(type->bits) +
                                " is not supported");
            return true;
        case IR::TypeKind::Float:
            return true;
        case IR::TypeKind::Pointer:
            if (module_.pointerBits != 32)
                return fail("E051", position, "only 32-bit pointers are supported");
            return true;
        case IR::TypeKind::Array:
            if (type->count == 0)
                return fail("E051", position, "zero-sized array types are not supported");
            return validateMemoryType(type->element, position, depth + 1);
        case IR::TypeKind::Struct:
            if (type->packed)
                return fail("E056", position, "packed structs are not supported");
            if (type->fields.empty())
                return fail("E051", position, "empty struct types are not supported");
            for (const IR::TypePtr &field : type->fields)
                if (!validateMemoryType(field, position, depth + 1))
                    return false;
            return true;
        case IR::TypeKind::Vector:
            return fail("E051", position, "vector types are not supported");
        case IR::TypeKind::Double:
            return fail("E051", position, "double/half floating-point types are not supported");
        default:
            return fail("E051", position, "unsupported memory type");
        }
    }

    bool Lowerer::validateFunctions()
    {
        for (const IR::Function &function : module_.functions)
        {
            if (function.parameters.size() > IR::MAX_CALL_ARITY)
                return fail("E053", function.position,
                            "function '@" + function.name + "' has more than 16 parameters");
            if (function.name.rfind("llvm.", 0) == 0)
            {
                if (!function.isDeclaration)
                    return fail("E051", function.position,
                                "defining a llvm.* intrinsic is not supported");
                continue;
            }
            if (function.vararg)
                return fail("E051", function.position,
                            "variadic function '@" + function.name + "' is not supported");
            if (function.returnType != nullptr &&
                function.returnType->kind != IR::TypeKind::Void &&
                !validateScalarType(function.returnType, function.position, "the return type"))
                return false;
            for (const IR::Parameter &parameter : function.parameters)
                if (!validateScalarType(parameter.type, parameter.position,
                                        "a function parameter"))
                    return false;
        }
        return true;
    }

    bool Lowerer::structFieldOffset(const IR::TypePtr &structure, std::uint64_t index,
                                    qword &offset, TOOL::SourcePosition position)
    {
        qword cursor = 0;
        for (std::size_t i = 0; i < structure->fields.size(); ++i)
        {
            const qword alignment = alignOf(structure->fields[i]);
            cursor = alignTo(cursor, alignment);
            if (i == index)
            {
                offset = cursor;
                return true;
            }
            const qword fieldSize = sizeOf(structure->fields[i]);
            if (fieldSize == 0)
                return fail("E051", position, "zero-sized struct fields are not supported");
            cursor += fieldSize;
        }
        return fail("E056", position, "struct index is out of range");
    }

    bool Lowerer::encodeValue(const IR::TypePtr &type, const IR::Value &value,
                              std::vector<byte> &out, int depth)
    {
        if (type == nullptr || depth > IR::MAX_TYPE_DEPTH)
            return fail("E056", value.position, "unsupported global initializer type");

        const auto appendZeros = [&out](qword count) {
            out.insert(out.end(), static_cast<std::size_t>(count), byte{0});
        };

        if (value.kind == IR::Value::Kind::Zero || value.kind == IR::Value::Kind::Undef ||
            value.kind == IR::Value::Kind::Null)
        {
            const qword size = sizeOf(type);
            if (size == 0)
                return fail("E056", value.position, "zero-sized global initializer");
            appendZeros(size);
            return true;
        }

        switch (type->kind)
        {
        case IR::TypeKind::Int:
        {
            const qword size = sizeOf(type);
            if (size == 0)
                return fail("E056", value.position, "unsupported integer global type");
            if (value.kind != IR::Value::Kind::Int)
                return fail("E056", value.position, "integer global needs an integer initializer");
            std::uint64_t bits = value.intBits;
            if (type->bits == 1)
                bits &= 1u;
            else if (type->bits == 8)
                bits &= 0xFFu;
            else if (type->bits == 16)
                bits &= 0xFFFFu;
            else
                bits &= 0xFFFFFFFFu;
            for (qword i = 0; i < size; ++i)
                out.push_back(static_cast<byte>((bits >> (8 * i)) & 0xFFu));
            return true;
        }
        case IR::TypeKind::Float:
            if (value.kind != IR::Value::Kind::Float)
                return fail("E056", value.position, "float global needs a float initializer");
            for (int i = 0; i < 4; ++i)
                out.push_back(
                    static_cast<byte>((value.floatBits >> (8 * i)) & 0xFFu));
            return true;
        case IR::TypeKind::Pointer:
            if (value.kind == IR::Value::Kind::Int && value.intBits == 0)
            {
                appendZeros(4);
                return true;
            }
            return fail("E056", value.position,
                        "pointer global initializers cannot be relocated");
        case IR::TypeKind::Array:
        {
            const qword elementSize = sizeOf(type->element);
            if (elementSize == 0)
                return fail("E056", value.position, "unsupported array element type");
            if (value.kind == IR::Value::Kind::String)
            {
                if (type->element->kind != IR::TypeKind::Int ||
                    type->element->bits != 8)
                    return fail("E056", value.position,
                                "string initializer requires an [N x i8] type");
                if (value.bytes.size() > static_cast<std::size_t>(type->count))
                    return fail("E056", value.position,
                                "string initializer is longer than its array type");
                for (char c : value.bytes)
                    out.push_back(static_cast<byte>(c));
                appendZeros(type->count - static_cast<qword>(value.bytes.size()));
                return true;
            }
            if (value.kind != IR::Value::Kind::Aggregate)
                return fail("E056", value.position,
                            "array global needs an aggregate initializer");
            if (value.elements.size() > static_cast<std::size_t>(type->count))
                return fail("E056", value.position,
                            "too many elements in an array initializer");
            for (std::size_t i = 0; i < static_cast<std::size_t>(type->count); ++i)
            {
                if (i < value.elements.size())
                {
                    if (!encodeValue(type->element, value.elements[i], out, depth + 1))
                        return false;
                }
                else
                {
                    appendZeros(elementSize);
                }
            }
            return true;
        }
        case IR::TypeKind::Struct:
        {
            if (value.kind != IR::Value::Kind::Aggregate)
                return fail("E056", value.position,
                            "struct global needs an aggregate initializer");
            if (value.elements.size() > type->fields.size())
                return fail("E056", value.position,
                            "too many elements in a struct initializer");
            qword cursor = 0;
            for (std::size_t i = 0; i < type->fields.size(); ++i)
            {
                const qword alignment = alignOf(type->fields[i]);
                const qword offset = alignTo(cursor, alignment);
                appendZeros(offset - cursor);
                cursor = offset;
                if (i < value.elements.size())
                {
                    if (!encodeValue(type->fields[i], value.elements[i], out, depth + 1))
                        return false;
                }
                else
                {
                    const qword fieldSize = sizeOf(type->fields[i]);
                    if (fieldSize == 0)
                        return fail("E056", value.position,
                                    "zero-sized struct fields are not supported");
                    appendZeros(fieldSize);
                }
                cursor += sizeOf(type->fields[i]);
            }
            const qword total = sizeOf(type);
            if (total < cursor)
                return fail("E056", value.position, "invalid struct layout");
            appendZeros(total - cursor);
            return true;
        }
        default:
            return fail("E056", value.position, "unsupported global initializer type");
        }
    }

    bool Lowerer::emitGlobals(std::string &constants)
    {
        for (const IR::Global &global : module_.globals)
        {
            if (globalIndex_.find(global.name) != globalIndex_.end())
                return fail("E053", global.position,
                            "duplicate global '@" + global.name + "'");
            if (!validateMemoryType(global.type, global.position, 0))
                return false;
            if (sizeOf(global.type) > MAX_GLOBAL_BYTES)
                return fail("E056", global.position, "global initializer exceeds 16 MiB");

            std::vector<byte> bytes;
            if (!encodeValue(global.type, global.initializer, bytes, 0))
                return false;
            if (bytes.size() > MAX_GLOBAL_BYTES)
                return fail("E056", global.position, "global initializer exceeds 16 MiB");

            const std::string name = uniqueName(sanitizeIdentifier(global.name));
            const int index = static_cast<int>(globalIndex_.size());
            globalIndex_[global.name] = index;

            constants += ".string ";
            constants += name;
            constants += " \"";
            constants += TOOL::escapeBytes(
                std::span<const byte>(bytes.data(), bytes.size()));
            constants += "\"\n";
        }
        return true;
    }

    // --- value materialization ---------------------------------------------

    void Lowerer::materialize(int destination, std::uint32_t bits)
    {
        emit("zero " + reg(destination));
        const std::uint32_t low = bits & 0xFFFFu;
        const std::uint32_t high = (bits >> 16) & 0xFFFFu;
        if (low != 0)
            emit("llo " + reg(destination) + ", " + std::to_string(low));
        if (high != 0)
            emit("lhi " + reg(destination) + ", " + std::to_string(high));
    }

    void Lowerer::maskToWidth(int destination, unsigned width)
    {
        if (width >= 32)
            return;
        const std::uint32_t mask = (1u << width) - 1u;
        materialize(TEMP1, mask);
        emit("band " + reg(destination) + ", " + reg(destination) + ", " + reg(TEMP1));
    }

    void Lowerer::signExtend(int destination, int source, unsigned width)
    {
        if (width >= 32)
        {
            if (destination != source)
                emit("mov " + reg(destination) + ", " + reg(source));
            return;
        }
        materialize(TEMP2, 32u - width);
        emit("shl " + reg(destination) + ", " + reg(source) + ", " + reg(TEMP2));
        emit("sar " + reg(destination) + ", " + reg(destination) + ", " + reg(TEMP2));
    }

    bool Lowerer::gepOffset(const IR::TypePtr &source, const std::vector<IR::Value> &indices,
                            qword &constant,
                            std::vector<std::pair<const IR::Value *, qword>> &dynamic,
                            TOOL::SourcePosition position)
    {
        IR::TypePtr current = source;
        for (std::size_t i = 0; i < indices.size(); ++i)
        {
            qword scale = 0;
            if (i == 0)
            {
                scale = sizeOf(source);
            }
            else
            {
                if (current == nullptr)
                    return fail("E056", position, "invalid getelementptr type chain");
                if (current->kind == IR::TypeKind::Array)
                {
                    scale = sizeOf(current->element);
                    current = current->element;
                }
                else if (current->kind == IR::TypeKind::Struct)
                {
                    if (indices[i].kind != IR::Value::Kind::Int &&
                        indices[i].kind != IR::Value::Kind::Zero)
                        return fail("E056", position,
                                    "struct indices must be constant");
                    const std::uint64_t field = indices[i].intBits;
                    qword offset = 0;
                    if (!structFieldOffset(current, field, offset, position))
                        return false;
                    constant += offset;
                    current = current->fields[static_cast<std::size_t>(field)];
                    continue;
                }
                else if (current->kind == IR::TypeKind::Pointer)
                {
                    if (current->element == nullptr)
                        return fail("E051", position,
                                    "cannot index an opaque pointer type");
                    scale = sizeOf(current->element);
                    current = current->element;
                }
                else
                {
                    return fail("E056", position,
                                "getelementptr indexes a non-aggregate type");
                }
            }
            if (scale == 0)
                return fail("E056", position, "zero-sized getelementptr element");

            if (indices[i].kind == IR::Value::Kind::Int)
            {
                const std::uint64_t index =
                    static_cast<std::uint64_t>(static_cast<std::int64_t>(indices[i].intBits));
                constant += index * scale;
            }
            else if (indices[i].kind == IR::Value::Kind::Zero)
            {
                // no-op
            }
            else if (indices[i].kind == IR::Value::Kind::Local)
            {
                dynamic.emplace_back(&indices[i], scale);
            }
            else
            {
                return fail("E056", position, "unsupported getelementptr index");
            }
        }
        return true;
    }

    bool Lowerer::materializeGepAddress(int destination, const IR::Value &value)
    {
        qword constant = 0;
        std::vector<std::pair<const IR::Value *, qword>> dynamic;
        if (!gepOffset(value.sourceType, value.indices, constant, dynamic, value.position))
            return false;
        if (!dynamic.empty())
            return fail("E056", value.position,
                        "constant getelementptr has a non-constant index");

        if (value.hasBaseGlobal)
        {
            const auto found = globalIndex_.find(value.baseGlobal);
            if (found == globalIndex_.end())
            {
                if (functions_.find(value.baseGlobal) != functions_.end())
                    return fail("E051", value.position,
                                "function pointers are not supported");
                return fail("E051", value.position,
                            "global '@" + value.baseGlobal + "' has no storage");
            }
            usesConstAddr_ = true;
            materialize(0, static_cast<std::uint32_t>(found->second));
            emit("hostcall " + reg(destination) + ", const_addr");
        }
        else
        {
            materialize(destination, 0);
        }

        const std::uint32_t offset = static_cast<std::uint32_t>(constant);
        if (offset != 0)
        {
            materialize(TEMP1, offset);
            emit("add " + reg(destination) + ", " + reg(destination) + ", " + reg(TEMP1));
        }
        return true;
    }

    bool Lowerer::materializeValue(int destination, const IR::Value &value,
                                   const IR::TypePtr &type)
    {
        switch (value.kind)
        {
        case IR::Value::Kind::Local:
        {
            const int source = registerOf(value.name, value.position);
            if (source < 0)
                return false;
            if (source != destination)
                emit("mov " + reg(destination) + ", " + reg(source));
            return true;
        }
        case IR::Value::Kind::Int:
        {
            std::uint32_t bits = static_cast<std::uint32_t>(value.intBits);
            if (type != nullptr && type->kind == IR::TypeKind::Int)
            {
                if (type->bits == 1)
                    bits &= 1u;
                else if (type->bits == 8)
                    bits &= 0xFFu;
                else if (type->bits == 16)
                    bits &= 0xFFFFu;
            }
            materialize(destination, bits);
            return true;
        }
        case IR::Value::Kind::Float:
            materialize(destination, value.floatBits);
            return true;
        case IR::Value::Kind::Null:
        case IR::Value::Kind::Undef:
        case IR::Value::Kind::Zero:
            materialize(destination, 0);
            return true;
        case IR::Value::Kind::Global:
        {
            const auto found = globalIndex_.find(value.name);
            if (found == globalIndex_.end())
            {
                if (functions_.find(value.name) != functions_.end())
                    return fail("E051", value.position,
                                "function pointers are not supported");
                return fail("E051", value.position,
                            "global '@" + value.name + "' has no storage");
            }
            usesConstAddr_ = true;
            materialize(0, static_cast<std::uint32_t>(found->second));
            emit("hostcall " + reg(destination) + ", const_addr");
            return true;
        }
        case IR::Value::Kind::Gep:
            return materializeGepAddress(destination, value);
        case IR::Value::Kind::String:
        case IR::Value::Kind::Aggregate:
            return fail("E056", value.position,
                        "aggregate constants cannot be used as instruction operands");
        }
        return fail("E051", value.position, "unsupported operand");
    }

    int Lowerer::operandRegister(const IR::Value &value, const IR::TypePtr &type, int scratch)
    {
        if (value.kind == IR::Value::Kind::Local)
        {
            const int found = registerOf(value.name, value.position);
            return found;
        }
        if (!materializeValue(scratch, value, type))
            return -1;
        return scratch;
    }

    // --- instructions -------------------------------------------------------

    void Lowerer::emitBinary(const IR::Instruction &instruction, int destination)
    {
        const IR::TypePtr &type = instruction.type;
        if (type == nullptr || type->kind != IR::TypeKind::Int ||
            !isIntWidthSupported(type->bits))
        {
            fail("E051", instruction.position,
                 "integer arithmetic requires i1/i8/i16/i32 operands");
            return;
        }
        const unsigned width = type->bits;

        int left = operandRegister(instruction.operands[0], type, TEMP0);
        int right = operandRegister(instruction.operands[1], type, TEMP1);
        if (left < 0 || right < 0)
            return;

        const bool signedOp = instruction.op == IR::Instruction::Op::SDiv ||
                              instruction.op == IR::Instruction::Op::SRem ||
                              instruction.op == IR::Instruction::Op::AShr;
        if (signedOp && width < 32)
        {
            signExtend(TEMP0, left, width);
            left = TEMP0;
            signExtend(TEMP1, right, width);
            right = TEMP1;
        }

        std::string mnemonic;
        switch (instruction.op)
        {
        case IR::Instruction::Op::Add:
            mnemonic = "add";
            break;
        case IR::Instruction::Op::Sub:
            mnemonic = "sub";
            break;
        case IR::Instruction::Op::Mul:
            mnemonic = "mul";
            break;
        case IR::Instruction::Op::SDiv:
            mnemonic = "div";
            break;
        case IR::Instruction::Op::UDiv:
            mnemonic = "divu";
            break;
        case IR::Instruction::Op::SRem:
            mnemonic = "mod";
            break;
        case IR::Instruction::Op::URem:
            mnemonic = "modu";
            break;
        case IR::Instruction::Op::And:
            mnemonic = "band";
            break;
        case IR::Instruction::Op::Or:
            mnemonic = "bor";
            break;
        case IR::Instruction::Op::Xor:
            mnemonic = "bxor";
            break;
        case IR::Instruction::Op::Shl:
            mnemonic = "shl";
            break;
        case IR::Instruction::Op::LShr:
            mnemonic = "shr";
            break;
        case IR::Instruction::Op::AShr:
            mnemonic = "sar";
            break;
        default:
            break;
        }

        if (instruction.op == IR::Instruction::Op::Shl ||
            instruction.op == IR::Instruction::Op::LShr ||
            instruction.op == IR::Instruction::Op::AShr)
        {
            const std::uint32_t shiftMask = width >= 32 ? 31u : ((1u << width) - 1u);
            materialize(TEMP2, shiftMask);
            emit("band " + reg(TEMP2) + ", " + reg(right) + ", " + reg(TEMP2));
            right = TEMP2;
        }

        emit(mnemonic + " " + reg(destination) + ", " + reg(left) + ", " + reg(right));
        maskToWidth(destination, width);
    }

    void Lowerer::emitICmp(const IR::Instruction &instruction, int destination)
    {
        const IR::TypePtr &type = instruction.type;
        if (type == nullptr || type->kind != IR::TypeKind::Int ||
            !isIntWidthSupported(type->bits))
        {
            fail("E051", instruction.position,
                 "icmp requires i1/i8/i16/i32 operands");
            return;
        }
        const unsigned width = type->bits;
        const std::string &predicate = instruction.predicate;

        int left = operandRegister(instruction.operands[0], type, TEMP0);
        int right = operandRegister(instruction.operands[1], type, TEMP1);
        if (left < 0 || right < 0)
            return;

        std::string mnemonic;
        bool signedPredicate = false;
        if (predicate == "eq")
            mnemonic = "eq";
        else if (predicate == "ne")
            mnemonic = "ne";
        else if (predicate == "slt")
            mnemonic = "lt", signedPredicate = true;
        else if (predicate == "sle")
            mnemonic = "le", signedPredicate = true;
        else if (predicate == "sgt")
            mnemonic = "gt", signedPredicate = true;
        else if (predicate == "sge")
            mnemonic = "ge", signedPredicate = true;
        else if (predicate == "ult")
            mnemonic = "ltu";
        else if (predicate == "ule")
            mnemonic = "leu";
        else if (predicate == "ugt")
            mnemonic = "gtu";
        else if (predicate == "uge")
            mnemonic = "geu";
        else
        {
            fail("E051", instruction.position,
                 "unsupported icmp predicate '" + predicate + "'");
            return;
        }

        if (signedPredicate && width < 32)
        {
            signExtend(TEMP0, left, width);
            left = TEMP0;
            signExtend(TEMP1, right, width);
            right = TEMP1;
        }
        emit(mnemonic + " " + reg(destination) + ", " + reg(left) + ", " + reg(right));
    }

    void Lowerer::emitFCmp(const IR::Instruction &instruction, int destination)
    {
        if (instruction.type == nullptr ||
            instruction.type->kind != IR::TypeKind::Float)
        {
            fail("E051", instruction.position, "fcmp requires float operands");
            return;
        }
        int left = operandRegister(instruction.operands[0], instruction.type, TEMP0);
        int right = operandRegister(instruction.operands[1], instruction.type, TEMP1);
        if (left < 0 || right < 0)
            return;

        const std::string &predicate = instruction.predicate;
        const std::string lhs = reg(left);
        const std::string rhs = reg(right);
        const std::string out = reg(destination);

        if (predicate == "false")
        {
            materialize(destination, 0);
            return;
        }
        if (predicate == "true")
        {
            materialize(destination, 1);
            return;
        }
        if (predicate == "une")
        {
            emit("fne " + out + ", " + lhs + ", " + rhs);
            return;
        }
        if (predicate == "oeq")
        {
            emit("feq " + out + ", " + lhs + ", " + rhs);
            return;
        }
        if (predicate == "ogt")
        {
            emit("fgt " + out + ", " + lhs + ", " + rhs);
            return;
        }
        if (predicate == "oge")
        {
            emit("fge " + out + ", " + lhs + ", " + rhs);
            return;
        }
        if (predicate == "olt")
        {
            emit("flt " + out + ", " + lhs + ", " + rhs);
            return;
        }
        if (predicate == "ole")
        {
            emit("fle " + out + ", " + lhs + ", " + rhs);
            return;
        }
        if (predicate == "one")
        {
            emit("fne " + out + ", " + lhs + ", " + rhs);
            emit("fne " + reg(TEMP2) + ", " + lhs + ", " + lhs);
            emit("fne " + reg(TEMP3) + ", " + rhs + ", " + rhs);
            emit("bor " + reg(TEMP2) + ", " + reg(TEMP2) + ", " + reg(TEMP3));
            materialize(TEMP3, 0);
            emit("eq " + reg(TEMP3) + ", " + reg(TEMP2) + ", " + reg(TEMP3));
            emit("band " + out + ", " + out + ", " + reg(TEMP3));
            return;
        }
        if (predicate == "ueq")
        {
            emit("flt " + reg(TEMP2) + ", " + lhs + ", " + rhs);
            emit("fgt " + reg(TEMP3) + ", " + lhs + ", " + rhs);
            emit("bor " + reg(TEMP2) + ", " + reg(TEMP2) + ", " + reg(TEMP3));
            materialize(TEMP3, 0);
            emit("eq " + out + ", " + reg(TEMP2) + ", " + reg(TEMP3));
            return;
        }
        if (predicate == "ult" || predicate == "ule" || predicate == "ugt" || predicate == "uge")
        {
            if (predicate == "ult")
                emit("fge " + reg(TEMP2) + ", " + lhs + ", " + rhs);
            else if (predicate == "ule")
                emit("fgt " + reg(TEMP2) + ", " + lhs + ", " + rhs);
            else if (predicate == "ugt")
                emit("fle " + reg(TEMP2) + ", " + lhs + ", " + rhs);
            else
                emit("flt " + reg(TEMP2) + ", " + lhs + ", " + rhs);
            materialize(TEMP3, 0);
            emit("eq " + out + ", " + reg(TEMP2) + ", " + reg(TEMP3));
            return;
        }
        if (predicate == "ord" || predicate == "uno")
        {
            emit("fne " + reg(TEMP2) + ", " + lhs + ", " + lhs);
            emit("fne " + reg(TEMP3) + ", " + rhs + ", " + rhs);
            emit("bor " + reg(TEMP2) + ", " + reg(TEMP2) + ", " + reg(TEMP3));
            if (predicate == "uno")
            {
                emit("mov " + out + ", " + reg(TEMP2));
            }
            else
            {
                materialize(TEMP3, 0);
                emit("eq " + out + ", " + reg(TEMP2) + ", " + reg(TEMP3));
            }
            return;
        }
        fail("E051", instruction.position,
             "unsupported fcmp predicate '" + predicate + "'");
    }

    void Lowerer::emitConversion(const IR::Instruction &instruction, int destination)
    {
        const IR::TypePtr &source = instruction.type;
        const IR::TypePtr &target = instruction.resultType;
        if (source == nullptr || target == nullptr)
        {
            fail("E059", instruction.position, "internal: conversion type is missing");
            return;
        }
        const auto integer = [](const IR::TypePtr &type) {
            return type != nullptr && type->kind == IR::TypeKind::Int &&
                   isIntWidthSupported(type->bits);
        };
        const auto scalar = [&integer](const IR::TypePtr &type) {
            return integer(type) || type->kind == IR::TypeKind::Float ||
                   type->kind == IR::TypeKind::Pointer;
        };

        switch (instruction.op)
        {
        case IR::Instruction::Op::Trunc:
        case IR::Instruction::Op::ZExt:
        case IR::Instruction::Op::SExt:
            if (!integer(source) || !integer(target))
            {
                fail("E051", instruction.position,
                     "integer conversions require i1/i8/i16/i32 types");
                return;
            }
            break;
        case IR::Instruction::Op::BitCast:
            if (!scalar(source) || !scalar(target) || sizeOf(source) == 0 ||
                sizeOf(source) != sizeOf(target))
            {
                fail("E051", instruction.position,
                     "bitcast requires equal, supported scalar widths");
                return;
            }
            break;
        case IR::Instruction::Op::PtrToInt:
            if (source->kind != IR::TypeKind::Pointer || !integer(target) ||
                target->bits != 32)
            {
                fail("E051", instruction.position,
                     "ptrtoint requires a pointer and an i32 result");
                return;
            }
            break;
        case IR::Instruction::Op::IntToPtr:
            if (!integer(source) || source->bits != 32 ||
                target->kind != IR::TypeKind::Pointer)
            {
                fail("E051", instruction.position,
                     "inttoptr requires an i32 and a pointer result");
                return;
            }
            break;
        case IR::Instruction::Op::SIToFP:
            if (!integer(source) || target->kind != IR::TypeKind::Float)
            {
                fail("E051", instruction.position,
                     "sitofp requires an integer and a float result");
                return;
            }
            break;
        case IR::Instruction::Op::FPToSI:
            if (source->kind != IR::TypeKind::Float || !integer(target))
            {
                fail("E051", instruction.position,
                     "fptosi requires a float and an integer result");
                return;
            }
            break;
        default:
            fail("E051", instruction.position, "unsupported conversion");
            return;
        }

        int value = operandRegister(instruction.operands[0], source, TEMP0);
        if (value < 0)
            return;

        switch (instruction.op)
        {
        case IR::Instruction::Op::Trunc:
        case IR::Instruction::Op::ZExt:
            if (value != destination)
                emit("mov " + reg(destination) + ", " + reg(value));
            maskToWidth(destination, target->bits);
            return;
        case IR::Instruction::Op::SExt:
            signExtend(destination, value, source->bits);
            maskToWidth(destination, target->bits);
            return;
        case IR::Instruction::Op::BitCast:
        case IR::Instruction::Op::PtrToInt:
        case IR::Instruction::Op::IntToPtr:
            if (value != destination)
                emit("mov " + reg(destination) + ", " + reg(value));
            return;
        case IR::Instruction::Op::SIToFP:
            signExtend(TEMP0, value, source->bits);
            emit("i2f " + reg(destination) + ", " + reg(TEMP0));
            return;
        case IR::Instruction::Op::FPToSI:
            emit("f2i " + reg(destination) + ", " + reg(value));
            maskToWidth(destination, target->bits);
            return;
        default:
            return;
        }
    }

    void Lowerer::emitLoad(const IR::Instruction &instruction, int destination)
    {
        const IR::TypePtr &type = instruction.type;
        if (!validateMemoryType(type, instruction.position, 0))
            return;
        const qword size = sizeOf(type);
        const int pointer =
            operandRegister(instruction.operands[0], nullptr, TEMP3);
        if (pointer < 0)
            return;

        if (size == 4)
        {
            emit("load " + reg(destination) + ", " + reg(pointer) + ", 0");
            return;
        }
        if (size != 1 && size != 2)
        {
            fail("E051", instruction.position, "unsupported load width");
            return;
        }
        std::uint32_t mask = 0xFFFFu;
        if (size == 1)
            mask = type->kind == IR::TypeKind::Int && type->bits == 1 ? 1u : 0xFFu;
        materialize(TEMP1, mask);
        emit("load " + reg(TEMP0) + ", " + reg(pointer) + ", 0");
        emit("band " + reg(destination) + ", " + reg(TEMP0) + ", " + reg(TEMP1));
    }

    void Lowerer::emitStore(const IR::Instruction &instruction)
    {
        const IR::TypePtr &type = instruction.type;
        if (!validateMemoryType(type, instruction.position, 0))
            return;
        const qword size = sizeOf(type);
        const int pointer =
            operandRegister(instruction.operands[1], nullptr, TEMP3);
        if (pointer < 0)
            return;

        if (size == 4)
        {
            if (instruction.operands[0].kind == IR::Value::Kind::Local)
            {
                const int value = operandRegister(instruction.operands[0], type, TEMP2);
                if (value < 0)
                    return;
                emit("sto " + reg(value) + ", " + reg(pointer) + ", 0");
            }
            else
            {
                if (!materializeValue(TEMP2, instruction.operands[0], type))
                    return;
                emit("sto " + reg(TEMP2) + ", " + reg(pointer) + ", 0");
            }
            return;
        }
        if (size != 1 && size != 2)
        {
            fail("E051", instruction.position, "unsupported store width");
            return;
        }

        std::uint32_t mask = 0xFFFFu;
        if (size == 1)
            mask = type->kind == IR::TypeKind::Int && type->bits == 1 ? 1u : 0xFFu;
        int value = operandRegister(instruction.operands[0], type, TEMP2);
        if (value < 0)
            return;
        materialize(TEMP1, mask);
        emit("band " + reg(TEMP2) + ", " + reg(value) + ", " + reg(TEMP1));
        emit("bnot " + reg(TEMP1) + ", " + reg(TEMP1));
        emit("load " + reg(TEMP0) + ", " + reg(pointer) + ", 0");
        emit("band " + reg(TEMP0) + ", " + reg(TEMP0) + ", " + reg(TEMP1));
        emit("bor " + reg(TEMP0) + ", " + reg(TEMP0) + ", " + reg(TEMP2));
        emit("sto " + reg(TEMP0) + ", " + reg(pointer) + ", 0");
    }

    void Lowerer::emitGetElementPtr(const IR::Instruction &instruction, int destination)
    {
        if (!validateMemoryType(instruction.type, instruction.position, 0))
            return;
        qword constant = 0;
        std::vector<std::pair<const IR::Value *, qword>> dynamic;
        std::vector<IR::Value> indices(instruction.operands.begin() + 1,
                                       instruction.operands.end());
        if (!gepOffset(instruction.type, indices, constant, dynamic, instruction.position))
            return;

        int base = operandRegister(instruction.operands[0], nullptr, TEMP0);
        if (base < 0)
            return;
        if (base != destination)
            emit("mov " + reg(destination) + ", " + reg(base));

        const std::uint32_t offset = static_cast<std::uint32_t>(constant);
        if (offset != 0)
        {
            materialize(TEMP1, offset);
            emit("add " + reg(destination) + ", " + reg(destination) + ", " + reg(TEMP1));
        }

        for (const auto &term : dynamic)
        {
            const int index = operandRegister(*term.first, nullptr, TEMP2);
            if (index < 0)
                return;
            const std::uint32_t scale = static_cast<std::uint32_t>(term.second);
            if (scale == 0)
                continue;
            materialize(TEMP1, scale);
            emit("mul " + reg(TEMP0) + ", " + reg(index) + ", " + reg(TEMP1));
            emit("add " + reg(destination) + ", " + reg(destination) + ", " + reg(TEMP0));
        }
    }

    void Lowerer::emitAlloca(const IR::Instruction &instruction, int destination)
    {
        if (!validateMemoryType(instruction.type, instruction.position, 0))
            return;
        qword size = sizeOf(instruction.type);
        if (size == 0)
            size = 1; // validated types are never zero-sized, but stay safe
        if (size > 0xFFFFFFFFull)
        {
            fail("E056", instruction.position, "alloca size does not fit 32 bits");
            return;
        }

        usesMemAlloc_ = true;
        if (instruction.operands.empty())
        {
            materialize(0, static_cast<std::uint32_t>(size));
            emit("hostcall " + reg(destination) + ", mem_alloc");
            return;
        }

        const int count = operandRegister(instruction.operands[0], nullptr, TEMP1);
        if (count < 0)
            return;
        materialize(TEMP2, static_cast<std::uint32_t>(size));
        emit("mul " + reg(0) + ", " + reg(count) + ", " + reg(TEMP2));
        emit("hostcall " + reg(destination) + ", mem_alloc");
    }

    void Lowerer::emitSelect(const IR::Instruction &instruction, int destination)
    {
        if (!validateScalarType(instruction.type, instruction.position, "select"))
            return;
        const int condition = operandRegister(instruction.operands[0], nullptr, TEMP0);
        if (condition < 0)
            return;
        const std::string falseLabel = newLabel();
        const std::string endLabel = newLabel();

        emit("jz " + reg(condition) + ", " + falseLabel);
        if (instruction.operands[1].kind == IR::Value::Kind::Local)
        {
            const int value =
                operandRegister(instruction.operands[1], instruction.type, TEMP2);
            if (value < 0)
                return;
            if (value != destination)
                emit("mov " + reg(destination) + ", " + reg(value));
        }
        else if (!materializeValue(destination, instruction.operands[1], instruction.type))
        {
            return;
        }
        emit("jmp " + endLabel);
        emitLabel(falseLabel);
        if (instruction.operands[2].kind == IR::Value::Kind::Local)
        {
            const int value =
                operandRegister(instruction.operands[2], instruction.type, TEMP2);
            if (value < 0)
                return;
            if (value != destination)
                emit("mov " + reg(destination) + ", " + reg(value));
        }
        else if (!materializeValue(destination, instruction.operands[2], instruction.type))
        {
            return;
        }
        emitLabel(endLabel);
    }

    bool Lowerer::emitEdgeCopies(std::size_t predecessor, const std::string &target)
    {
        const auto targetIt = blockIndex_.find(target);
        if (targetIt == blockIndex_.end())
            return fail("E051", function_->position,
                        "branch target '%" + target + "' does not exist");

        struct Copy
        {
            int destination = 0;
            int source = -1;
            bool constant = false;
            IR::Value value;
            IR::TypePtr type;
        };

        std::vector<Copy> copies;
        const std::string &predecessorName = function_->blocks[predecessor].name;
        for (const IR::Instruction &instruction :
             function_->blocks[targetIt->second].instructions)
        {
            if (instruction.op != IR::Instruction::Op::Phi)
                continue;
            const IR::Incoming *incoming = nullptr;
            for (const IR::Incoming &candidate : instruction.incoming)
                if (candidate.block == predecessorName)
                {
                    incoming = &candidate;
                    break;
                }
            if (incoming == nullptr)
                return fail("E051", instruction.position,
                            "phi has no incoming value from block '%" + predecessorName + "'");
            const int destination = registerOf(instruction.result, instruction.position);
            if (destination < 0)
                return false;
            Copy copy;
            copy.destination = destination;
            copy.type = instruction.type;
            if (incoming->value.kind == IR::Value::Kind::Local)
            {
                const int source = registerOf(incoming->value.name, incoming->value.position);
                if (source < 0)
                    return false;
                copy.source = source;
            }
            else
            {
                copy.constant = true;
                copy.value = incoming->value;
            }
            copies.push_back(std::move(copy));
        }

        std::vector<bool> done(copies.size(), false);
        std::size_t remaining = copies.size();
        std::size_t guard = 0;
        const std::size_t guardLimit = copies.size() * 4 + 16;
        while (remaining > 0)
        {
            if (++guard > guardLimit)
                return fail("E059", function_->position, "phi copy scheduling did not converge");

            bool progressed = false;
            for (std::size_t i = 0; i < copies.size(); ++i)
            {
                if (done[i])
                    continue;
                bool blocked = false;
                if (!copies[i].constant && copies[i].source == copies[i].destination)
                {
                    done[i] = true;
                    --remaining;
                    progressed = true;
                    continue;
                }
                for (std::size_t j = 0; j < copies.size(); ++j)
                {
                    if (done[j] || j == i || copies[j].constant)
                        continue;
                    if (copies[j].source == copies[i].destination)
                    {
                        blocked = true;
                        break;
                    }
                }
                if (blocked)
                    continue;

                if (copies[i].constant)
                {
                    if (!materializeValue(copies[i].destination, copies[i].value,
                                          copies[i].type))
                        return false;
                }
                else
                {
                    emit("mov " + reg(copies[i].destination) + ", " +
                         reg(copies[i].source));
                }
                done[i] = true;
                --remaining;
                progressed = true;
            }
            if (progressed)
                continue;

            std::size_t pick = copies.size();
            for (std::size_t i = 0; i < copies.size(); ++i)
                if (!done[i] && !copies[i].constant)
                {
                    pick = i;
                    break;
                }
            if (pick == copies.size())
                return fail("E059", function_->position, "phi copy cycle has no register source");
            emit("mov " + reg(TEMP0) + ", " + reg(copies[pick].source));
            const int saved = copies[pick].source;
            for (std::size_t i = 0; i < copies.size(); ++i)
                if (!done[i] && !copies[i].constant && copies[i].source == saved)
                    copies[i].source = TEMP0;
        }
        return true;
    }

    void Lowerer::emitBr(const IR::Instruction &instruction, std::size_t blockIndex)
    {
        if (instruction.labels.size() == 1)
        {
            if (!emitEdgeCopies(blockIndex, instruction.labels[0]))
                return;
            const auto target = blockIndex_.find(instruction.labels[0]);
            if (target == blockIndex_.end())
            {
                fail("E051", instruction.position, "unknown branch target");
                return;
            }
            emit("jmp .Lbb" + std::to_string(target->second));
            return;
        }
        if (instruction.labels.size() != 2)
        {
            fail("E051", instruction.position, "malformed conditional branch");
            return;
        }

        // A constant condition resolves at translation time.
        if (instruction.operands[0].kind == IR::Value::Kind::Int ||
            instruction.operands[0].kind == IR::Value::Kind::Zero)
        {
            const bool takeTrue = instruction.operands[0].kind == IR::Value::Kind::Int &&
                                  instruction.operands[0].intBits != 0;
            const std::string &taken = takeTrue ? instruction.labels[0]
                                                : instruction.labels[1];
            if (!emitEdgeCopies(blockIndex, taken))
                return;
            const auto target = blockIndex_.find(taken);
            if (target == blockIndex_.end())
            {
                fail("E051", instruction.position, "unknown branch target");
                return;
            }
            emit("jmp .Lbb" + std::to_string(target->second));
            return;
        }

        const int condition =
            operandRegister(instruction.operands[0], nullptr, TEMP0);
        if (condition < 0)
            return;
        const std::string falseEdge = newLabel();

        emit("jz " + reg(condition) + ", " + falseEdge);
        if (!emitEdgeCopies(blockIndex, instruction.labels[0]))
            return;
        const auto trueTarget = blockIndex_.find(instruction.labels[0]);
        if (trueTarget == blockIndex_.end())
        {
            fail("E051", instruction.position, "unknown branch target");
            return;
        }
        emit("jmp .Lbb" + std::to_string(trueTarget->second));
        emitLabel(falseEdge);
        if (!emitEdgeCopies(blockIndex, instruction.labels[1]))
            return;
        const auto falseTarget = blockIndex_.find(instruction.labels[1]);
        if (falseTarget == blockIndex_.end())
        {
            fail("E051", instruction.position, "unknown branch target");
            return;
        }
        emit("jmp .Lbb" + std::to_string(falseTarget->second));
    }

    void Lowerer::emitSwitch(const IR::Instruction &instruction, std::size_t blockIndex)
    {
        const int value = operandRegister(instruction.operands[0], instruction.type, TEMP3);
        if (value < 0)
            return;

        std::vector<std::string> edgeLabels;
        edgeLabels.reserve(instruction.cases.size());
        for (const auto &item : instruction.cases)
        {
            const std::string edge = newLabel();
            edgeLabels.push_back(edge);
            if (!materializeValue(TEMP1, item.first, instruction.type))
                return;
            emit("eq " + reg(TEMP0) + ", " + reg(value) + ", " + reg(TEMP1));
            emit("jnz " + reg(TEMP0) + ", " + edge);
        }
        const std::string defaultEdge = newLabel();
        emit("jmp " + defaultEdge);

        for (std::size_t i = 0; i < instruction.cases.size(); ++i)
        {
            emitLabel(edgeLabels[i]);
            if (!emitEdgeCopies(blockIndex, instruction.cases[i].second))
                return;
            const auto target = blockIndex_.find(instruction.cases[i].second);
            if (target == blockIndex_.end())
            {
                fail("E051", instruction.position, "unknown switch target");
                return;
            }
            emit("jmp .Lbb" + std::to_string(target->second));
        }

        emitLabel(defaultEdge);
        if (!emitEdgeCopies(blockIndex, instruction.defaultLabel))
            return;
        const auto target = blockIndex_.find(instruction.defaultLabel);
        if (target == blockIndex_.end())
        {
            fail("E051", instruction.position, "unknown switch default target");
            return;
        }
        emit("jmp .Lbb" + std::to_string(target->second));
    }

    void Lowerer::emitRet(const IR::Instruction &instruction)
    {
        if (instruction.operands.empty())
        {
            emit("ret " + reg(0));
            return;
        }
        int value = operandRegister(instruction.operands[0], instruction.type, TEMP0);
        if (value < 0)
            return;
        emit("ret " + reg(value));
    }

    bool Lowerer::emitCallArguments(const std::vector<IR::Value> &arguments,
                                    const std::vector<IR::TypePtr> &types)
    {
        const std::size_t count = arguments.size();
        std::vector<bool> done(count, false);
        const auto typeOf = [&types](std::size_t index) -> IR::TypePtr {
            return index < types.size() ? types[index] : IR::TypePtr();
        };

        // Address-valued arguments use r0 to index const_addr, so place the
        // non-argument-zero ones first and argument zero last.
        for (std::size_t i = 1; i < count; ++i)
        {
            if (arguments[i].kind == IR::Value::Kind::Global ||
                arguments[i].kind == IR::Value::Kind::Gep)
            {
                if (!materializeValue(static_cast<int>(i), arguments[i], typeOf(i)))
                    return false;
                done[i] = true;
            }
        }
        if (count > 0 && (arguments[0].kind == IR::Value::Kind::Global ||
                          arguments[0].kind == IR::Value::Kind::Gep))
        {
            if (!materializeValue(0, arguments[0], typeOf(0)))
                return false;
            done[0] = true;
        }
        for (std::size_t i = 0; i < count; ++i)
        {
            if (done[i])
                continue;
            if (!materializeValue(static_cast<int>(i), arguments[i], typeOf(i)))
                return false;
        }
        return true;
    }

    bool Lowerer::registerImport(const std::string &name, int arity)
    {
        if (!validImportName(name))
            return fail("E057", function_->position,
                        "import name '" + name +
                            "' is not a valid MoteVM identifier");
        const auto found = importIndex_.find(name);
        if (found != importIndex_.end())
        {
            if (found->second != arity)
                return fail("E057", function_->position,
                            "import '" + name + "' is used with different arities");
            return true;
        }
        importIndex_.emplace(name, arity);
        return true;
    }

    bool Lowerer::emitCall(const IR::Instruction &instruction, int destination)
    {
        if (instruction.callIndirect)
            return fail("E051", instruction.position,
                        "indirect calls are not supported");
        const auto found = functions_.find(instruction.callee);
        if (found == functions_.end())
            return fail("E051", instruction.position,
                        "call to unknown function '@" + instruction.callee + "'");
        const IR::Function &callee = *found->second;
        if (callee.vararg || instruction.callVararg)
            return fail("E051", instruction.position,
                        "variadic calls are not supported");
        if (instruction.operands.size() != callee.parameters.size())
            return fail("E051", instruction.position,
                        "call has " + std::to_string(instruction.operands.size()) +
                            " arguments but '@" + callee.name + "' expects " +
                            std::to_string(callee.parameters.size()));

        std::vector<IR::TypePtr> types;
        types.reserve(callee.parameters.size());
        for (const IR::Parameter &parameter : callee.parameters)
            types.push_back(parameter.type);

        if (!emitCallArguments(instruction.operands, types))
            return false;

        if (callee.isDeclaration)
        {
            if (!registerImport(callee.name, static_cast<int>(types.size())))
                return false;
            emit("hostcall " + reg(destination) + ", " + callee.name);
        }
        else
        {
            const auto name = functionNames_.find(callee.name);
            if (name == functionNames_.end())
                return fail("E059", instruction.position,
                            "internal: missing function name binding");
            emit("call " + reg(destination) + ", " + name->second);
        }
        return true;
    }

    std::string Lowerer::ensureMemcpy()
    {
        if (!memcpyName_.empty())
            return memcpyName_;
        memcpyName_ = uniqueName("__mote_memcpy");
        helpers_ += ".func " + memcpyName_ + " 3 auto\n";
        helpers_ += "    zero r18\n";
        helpers_ += "    zero r22\n";
        helpers_ += "    llo r22, 255\n";
        helpers_ += "    zero r24\n";
        helpers_ += "    llo r24, 65280\n";
        helpers_ += "    lhi r24, 65535\n";
        helpers_ += "    zero r25\n";
        helpers_ += "    llo r25, 1\n";
        helpers_ += ".Lmc_loop:\n";
        helpers_ += "    geu r19, r18, r2\n";
        helpers_ += "    jnz r19, .Lmc_done\n";
        helpers_ += "    add r20, r1, r18\n";
        helpers_ += "    load r21, r20, 0\n";
        helpers_ += "    band r21, r21, r22\n";
        helpers_ += "    add r20, r0, r18\n";
        helpers_ += "    load r23, r20, 0\n";
        helpers_ += "    band r23, r23, r24\n";
        helpers_ += "    bor r23, r23, r21\n";
        helpers_ += "    sto r23, r20, 0\n";
        helpers_ += "    add r18, r18, r25\n";
        helpers_ += "    jmp .Lmc_loop\n";
        helpers_ += ".Lmc_done:\n";
        helpers_ += "    ret r0\n";
        helpers_ += ".end\n";
        return memcpyName_;
    }

    std::string Lowerer::ensureMemset()
    {
        if (!memsetName_.empty())
            return memsetName_;
        memsetName_ = uniqueName("__mote_memset");
        helpers_ += ".func " + memsetName_ + " 3 auto\n";
        helpers_ += "    zero r18\n";
        helpers_ += "    zero r22\n";
        helpers_ += "    llo r22, 255\n";
        helpers_ += "    band r24, r1, r22\n";
        helpers_ += "    zero r23\n";
        helpers_ += "    llo r23, 65280\n";
        helpers_ += "    lhi r23, 65535\n";
        helpers_ += "    zero r25\n";
        helpers_ += "    llo r25, 1\n";
        helpers_ += ".Lms_loop:\n";
        helpers_ += "    geu r19, r18, r2\n";
        helpers_ += "    jnz r19, .Lms_done\n";
        helpers_ += "    add r20, r0, r18\n";
        helpers_ += "    load r21, r20, 0\n";
        helpers_ += "    band r21, r21, r23\n";
        helpers_ += "    bor r21, r21, r24\n";
        helpers_ += "    sto r21, r20, 0\n";
        helpers_ += "    add r18, r18, r25\n";
        helpers_ += "    jmp .Lms_loop\n";
        helpers_ += ".Lms_done:\n";
        helpers_ += "    ret r0\n";
        helpers_ += ".end\n";
        return memsetName_;
    }

    std::string Lowerer::ensureMemmove()
    {
        if (!memmoveName_.empty())
            return memmoveName_;
        memmoveName_ = uniqueName("__mote_memmove");
        helpers_ += ".func " + memmoveName_ + " 3 auto\n";
        helpers_ += "    zero r18\n";
        helpers_ += "    zero r22\n";
        helpers_ += "    llo r22, 255\n";
        helpers_ += "    zero r24\n";
        helpers_ += "    llo r24, 65280\n";
        helpers_ += "    lhi r24, 65535\n";
        helpers_ += "    zero r25\n";
        helpers_ += "    llo r25, 1\n";
        helpers_ += "    gtu r19, r0, r1\n";
        helpers_ += "    jnz r19, .Lmm_back\n";
        helpers_ += ".Lmm_fwd_loop:\n";
        helpers_ += "    geu r19, r18, r2\n";
        helpers_ += "    jnz r19, .Lmm_done\n";
        helpers_ += "    add r20, r1, r18\n";
        helpers_ += "    load r21, r20, 0\n";
        helpers_ += "    band r21, r21, r22\n";
        helpers_ += "    add r20, r0, r18\n";
        helpers_ += "    load r23, r20, 0\n";
        helpers_ += "    band r23, r23, r24\n";
        helpers_ += "    bor r23, r23, r21\n";
        helpers_ += "    sto r23, r20, 0\n";
        helpers_ += "    add r18, r18, r25\n";
        helpers_ += "    jmp .Lmm_fwd_loop\n";
        helpers_ += ".Lmm_back:\n";
        helpers_ += "    mov r18, r2\n";
        helpers_ += ".Lmm_back_loop:\n";
        helpers_ += "    jz r18, .Lmm_done\n";
        helpers_ += "    sub r18, r18, r25\n";
        helpers_ += "    add r20, r1, r18\n";
        helpers_ += "    load r21, r20, 0\n";
        helpers_ += "    band r21, r21, r22\n";
        helpers_ += "    add r20, r0, r18\n";
        helpers_ += "    load r23, r20, 0\n";
        helpers_ += "    band r23, r23, r24\n";
        helpers_ += "    bor r23, r23, r21\n";
        helpers_ += "    sto r23, r20, 0\n";
        helpers_ += "    jmp .Lmm_back_loop\n";
        helpers_ += ".Lmm_done:\n";
        helpers_ += "    ret r0\n";
        helpers_ += ".end\n";
        return memmoveName_;
    }

    bool Lowerer::emitIntrinsic(const IR::Instruction &instruction, int destination)
    {
        const std::string &name = instruction.callee;

        if (name.rfind("llvm.dbg.", 0) == 0 || name.rfind("llvm.lifetime.", 0) == 0 ||
            name == "llvm.assume" || name == "llvm.donothing" ||
            name == "llvm.prefetch" || name == "llvm.experimental.noalias.scope.decl" ||
            name.rfind("llvm.invariant.", 0) == 0 || name == "llvm.experimental.guard" ||
            name.rfind("llvm.stacksave", 0) == 0 ||
            name.rfind("llvm.stackrestore", 0) == 0)
            return true;

        if (name == "llvm.trap")
        {
            emit("trap InternalError");
            return true;
        }
        if (name == "llvm.debugtrap")
        {
            emit("breakpoint");
            return true;
        }

        if (name.rfind("llvm.memcpy", 0) == 0 || name.rfind("llvm.memmove", 0) == 0)
        {
            if (instruction.operands.size() < 3)
                return fail("E051", instruction.position, "malformed memory intrinsic");
            std::vector<IR::TypePtr> types(3, nullptr);
            const auto declaration = functions_.find(name);
            for (std::size_t i = 0; i < 3; ++i)
            {
                if (declaration != functions_.end() &&
                    i < declaration->second->parameters.size())
                    types[i] = declaration->second->parameters[i].type;
            }
            if (types[2] != nullptr &&
                (types[2]->kind != IR::TypeKind::Int || types[2]->bits != 32))
                return fail("E051", instruction.position,
                            "memory intrinsic length must be i32");
            const std::vector<IR::Value> arguments(instruction.operands.begin(),
                                                   instruction.operands.begin() + 3);
            if (!emitCallArguments(arguments, types))
                return false;
            const std::string helper = name.rfind("llvm.memcpy", 0) == 0
                                           ? ensureMemcpy()
                                           : ensureMemmove();
            emit("call " + reg(destination) + ", " + helper);
            return true;
        }
        if (name.rfind("llvm.memset", 0) == 0)
        {
            if (instruction.operands.size() < 3)
                return fail("E051", instruction.position, "malformed memset intrinsic");
            std::vector<IR::TypePtr> types(3, nullptr);
            const auto declaration = functions_.find(name);
            for (std::size_t i = 0; i < 3; ++i)
                if (declaration != functions_.end() &&
                    i < declaration->second->parameters.size())
                    types[i] = declaration->second->parameters[i].type;
            if (types[2] != nullptr &&
                (types[2]->kind != IR::TypeKind::Int || types[2]->bits != 32))
                return fail("E051", instruction.position,
                            "memory intrinsic length must be i32");
            const std::vector<IR::Value> arguments(instruction.operands.begin(),
                                                   instruction.operands.begin() + 3);
            if (!emitCallArguments(arguments, types))
                return false;
            emit("call " + reg(destination) + ", " + ensureMemset());
            return true;
        }
        if (name == "llvm.fabs.f32")
        {
            const int value = operandRegister(instruction.operands[0], nullptr, TEMP0);
            if (value < 0)
                return false;
            emit("fabs " + reg(destination) + ", " + reg(value));
            return true;
        }
        if (name == "llvm.sqrt.f32")
        {
            const int value = operandRegister(instruction.operands[0], nullptr, TEMP0);
            if (value < 0)
                return false;
            emit("fsqrt " + reg(destination) + ", " + reg(value));
            return true;
        }
        if (name.rfind("llvm.fmuladd.", 0) == 0 || name.rfind("llvm.fma.", 0) == 0)
        {
            if (instruction.type == nullptr ||
                instruction.type->kind != IR::TypeKind::Float ||
                instruction.operands.size() != 3)
                return fail("E051", instruction.position,
                            "fmuladd/fma is only supported for float");
            const int left =
                operandRegister(instruction.operands[0], instruction.type, TEMP0);
            const int right =
                operandRegister(instruction.operands[1], instruction.type, TEMP1);
            const int addend =
                operandRegister(instruction.operands[2], instruction.type, TEMP3);
            if (left < 0 || right < 0 || addend < 0)
                return false;
            emit("fmul " + reg(TEMP2) + ", " + reg(left) + ", " + reg(right));
            emit("fadd " + reg(destination) + ", " + reg(TEMP2) + ", " + reg(addend));
            return true;
        }
        if (name.rfind("llvm.smax.", 0) == 0 || name.rfind("llvm.smin.", 0) == 0 ||
            name.rfind("llvm.umax.", 0) == 0 || name.rfind("llvm.umin.", 0) == 0)
        {
            if (instruction.operands.size() != 2)
                return fail("E051", instruction.position,
                            "malformed min/max intrinsic");
            if (instruction.type == nullptr ||
                instruction.type->kind != IR::TypeKind::Int ||
                !isIntWidthSupported(instruction.type->bits))
                return fail("E051", instruction.position,
                            "min/max intrinsics require i1/i8/i16/i32");
            const bool isMax = name.rfind("llvm.smax.", 0) == 0 ||
                               name.rfind("llvm.umax.", 0) == 0;
            const bool isSigned = name.rfind("llvm.smax.", 0) == 0 ||
                                  name.rfind("llvm.smin.", 0) == 0;
            const unsigned width =
                instruction.type->kind == IR::TypeKind::Int ? instruction.type->bits : 32;
            int left = operandRegister(instruction.operands[0], instruction.type, TEMP0);
            int right = operandRegister(instruction.operands[1], instruction.type, TEMP1);
            if (left < 0 || right < 0)
                return false;
            if (isSigned && width < 32)
            {
                signExtend(TEMP0, left, width);
                left = TEMP0;
                signExtend(TEMP1, right, width);
                right = TEMP1;
            }
            const std::string pickRight = newLabel();
            const std::string done = newLabel();
            const std::string compare = isSigned ? (isMax ? "gt" : "lt")
                                                 : (isMax ? "gtu" : "ltu");
            emit(compare + " " + reg(TEMP2) + ", " + reg(left) + ", " + reg(right));
            emit("jz " + reg(TEMP2) + ", " + pickRight);
            emit("mov " + reg(destination) + ", " + reg(left));
            emit("jmp " + done);
            emitLabel(pickRight);
            emit("mov " + reg(destination) + ", " + reg(right));
            emitLabel(done);
            maskToWidth(destination, width);
            return true;
        }
        if (name.rfind("llvm.expect.", 0) == 0)
        {
            if (instruction.operands.empty())
                return fail("E051", instruction.position, "malformed llvm.expect");
            return materializeValue(destination, instruction.operands[0],
                                    instruction.type);
        }

        return fail("E051", instruction.position,
                    "unsupported intrinsic '@" + name + "'");
    }

    bool Lowerer::emitInstruction(const IR::Instruction &instruction,
                                  std::size_t blockIndex)
    {
        const int destination = instruction.result.empty()
                                    ? TEMP4
                                    : registerOf(instruction.result, instruction.position);
        if (destination < 0)
            return false;

        switch (instruction.op)
        {
        case IR::Instruction::Op::Unsupported:
            return fail("E051", instruction.position,
                        "unsupported instruction '" + instruction.unsupported + "'");
        case IR::Instruction::Op::Phi:
            return true; // copies are emitted at the predecessor edges
        case IR::Instruction::Op::Alloca:
            emitAlloca(instruction, destination);
            return !failed_;
        case IR::Instruction::Op::Load:
            emitLoad(instruction, destination);
            return !failed_;
        case IR::Instruction::Op::Store:
            emitStore(instruction);
            return !failed_;
        case IR::Instruction::Op::GetElementPtr:
            emitGetElementPtr(instruction, destination);
            return !failed_;
        case IR::Instruction::Op::Add:
        case IR::Instruction::Op::Sub:
        case IR::Instruction::Op::Mul:
        case IR::Instruction::Op::SDiv:
        case IR::Instruction::Op::UDiv:
        case IR::Instruction::Op::SRem:
        case IR::Instruction::Op::URem:
        case IR::Instruction::Op::And:
        case IR::Instruction::Op::Or:
        case IR::Instruction::Op::Xor:
        case IR::Instruction::Op::Shl:
        case IR::Instruction::Op::LShr:
        case IR::Instruction::Op::AShr:
            emitBinary(instruction, destination);
            return !failed_;
        case IR::Instruction::Op::FAdd:
        case IR::Instruction::Op::FSub:
        case IR::Instruction::Op::FMul:
        case IR::Instruction::Op::FDiv:
        {
            int left = operandRegister(instruction.operands[0], instruction.type, TEMP0);
            int right = operandRegister(instruction.operands[1], instruction.type, TEMP1);
            if (left < 0 || right < 0)
                return false;
            std::string mnemonic = "fadd";
            if (instruction.op == IR::Instruction::Op::FSub)
                mnemonic = "fsub";
            else if (instruction.op == IR::Instruction::Op::FMul)
                mnemonic = "fmul";
            else if (instruction.op == IR::Instruction::Op::FDiv)
                mnemonic = "fdiv";
            emit(mnemonic + " " + reg(destination) + ", " + reg(left) + ", " +
                 reg(right));
            return true;
        }
        case IR::Instruction::Op::FNeg:
        {
            const int value = operandRegister(instruction.operands[0], instruction.type, TEMP0);
            if (value < 0)
                return false;
            emit("fneg " + reg(destination) + ", " + reg(value));
            return true;
        }
        case IR::Instruction::Op::ICmp:
            emitICmp(instruction, destination);
            return !failed_;
        case IR::Instruction::Op::FCmp:
            emitFCmp(instruction, destination);
            return !failed_;
        case IR::Instruction::Op::Trunc:
        case IR::Instruction::Op::ZExt:
        case IR::Instruction::Op::SExt:
        case IR::Instruction::Op::BitCast:
        case IR::Instruction::Op::PtrToInt:
        case IR::Instruction::Op::IntToPtr:
        case IR::Instruction::Op::SIToFP:
        case IR::Instruction::Op::FPToSI:
            emitConversion(instruction, destination);
            return !failed_;
        case IR::Instruction::Op::Select:
            emitSelect(instruction, destination);
            return !failed_;
        case IR::Instruction::Op::Freeze:
            return materializeValue(destination, instruction.operands[0],
                                    instruction.type);
        case IR::Instruction::Op::Call:
            if (instruction.callee.rfind("llvm.", 0) == 0)
                return emitIntrinsic(instruction, destination);
            return emitCall(instruction, destination);
        case IR::Instruction::Op::Ret:
            emitRet(instruction);
            return !failed_;
        case IR::Instruction::Op::Br:
            emitBr(instruction, blockIndex);
            return !failed_;
        case IR::Instruction::Op::Switch:
            emitSwitch(instruction, blockIndex);
            return !failed_;
        case IR::Instruction::Op::Unreachable:
            emit("trap InternalError");
            return true;
        }
        return fail("E051", instruction.position, "unsupported instruction");
    }

    bool Lowerer::validateOperands(const IR::Function &function)
    {
        const auto checkValue = [this](const IR::Value &value) -> bool {
            if (value.kind != IR::Value::Kind::Local)
                return true;
            if (registers_.find(value.name) == registers_.end())
                return fail("E051", value.position,
                            "value '%" + value.name + "' is not defined");
            return true;
        };

        for (const IR::BasicBlock &block : function.blocks)
        {
            for (const IR::Instruction &instruction : block.instructions)
            {
                for (const IR::Value &operand : instruction.operands)
                    if (!checkValue(operand))
                        return false;
                for (const IR::Incoming &incoming : instruction.incoming)
                    if (!checkValue(incoming.value))
                        return false;
                if (instruction.op == IR::Instruction::Op::Br)
                {
                    for (const std::string &label : instruction.labels)
                        if (blockIndex_.find(label) == blockIndex_.end())
                            return fail("E051", instruction.position,
                                        "branch target '%" + label + "' does not exist");
                }
                if (instruction.op == IR::Instruction::Op::Switch)
                {
                    if (blockIndex_.find(instruction.defaultLabel) == blockIndex_.end())
                        return fail("E051", instruction.position,
                                    "switch default target does not exist");
                    for (const auto &item : instruction.cases)
                        if (blockIndex_.find(item.second) == blockIndex_.end())
                            return fail("E051", instruction.position,
                                        "switch target does not exist");
                }
            }
        }
        return true;
    }

    bool Lowerer::lowerFunction(const IR::Function &function)
    {
        function_ = &function;
        registers_.clear();
        blockIndex_.clear();
        nextLabel_ = 0;

        int next = IR::FIRST_SSA_REGISTER;
        for (const IR::Parameter &parameter : function.parameters)
        {
            if (registers_.find(parameter.name) != registers_.end())
                return fail("E053", parameter.position,
                            "duplicate parameter name '%" + parameter.name + "'");
            if (next >= 256)
                return fail("E054", parameter.position,
                            "function needs more than 238 registers");
            registers_[parameter.name] = next++;
        }
        for (const IR::BasicBlock &block : function.blocks)
        {
            for (const IR::Instruction &instruction : block.instructions)
            {
                if (instruction.result.empty())
                    continue;
                if (registers_.find(instruction.result) != registers_.end())
                    return fail("E053", instruction.position,
                                "value '%" + instruction.result + "' is defined twice");
                if (next >= 256)
                    return fail("E054", instruction.position,
                                "function needs more than 238 SSA registers");
                registers_[instruction.result] = next++;
            }
        }

        for (std::size_t i = 0; i < function.blocks.size(); ++i)
        {
            if (blockIndex_.find(function.blocks[i].name) != blockIndex_.end())
                return fail("E053", function.blocks[i].position,
                            "duplicate basic block label '" + function.blocks[i].name + "'");
            blockIndex_[function.blocks[i].name] = i;
        }

        if (!validateOperands(function))
            return false;

        const auto emittedName = functionNames_.find(function.name);
        if (emittedName == functionNames_.end())
            return fail("E059", function.position, "internal: missing function name binding");

        body_ += ".func " + emittedName->second + " " +
                 std::to_string(function.parameters.size()) + " auto";
        if (!function.internalLinkage)
            body_ += ", flags=0x01";
        body_ += "\n";

        for (std::size_t i = 0; i < function.parameters.size(); ++i)
        {
            const int target = registers_[function.parameters[i].name];
            emit("mov " + reg(target) + ", " + reg(static_cast<int>(i)));
        }

        for (std::size_t i = 0; i < function.blocks.size(); ++i)
        {
            emitLabel(".Lbb" + std::to_string(i));
            for (const IR::Instruction &instruction : function.blocks[i].instructions)
                if (!emitInstruction(instruction, i))
                    return false;
        }
        body_ += ".end\n";
        return true;
    }

    bool Lowerer::emitEntry(std::string &entryName)
    {
        const auto found = functions_.find(options_.entry);
        if (found == functions_.end())
            return fail("E052", TOOL::SourcePosition{1, 1},
                        "entry function '@" + options_.entry + "' was not found");
        const IR::Function &function = *found->second;
        if (function.isDeclaration)
            return fail("E052", function.position,
                        "entry function '@" + function.name + "' is only declared");

        const std::string &name = functionNames_[function.name];
        if (function.parameters.empty())
        {
            entryName = name;
            return true;
        }

        const std::string wrapper = uniqueName("__mote_entry");
        body_ += ".func " + wrapper + " 0 auto\n";
        for (std::size_t i = 0; i < function.parameters.size(); ++i)
            emit("zero " + reg(static_cast<int>(i)));
        emit("call r18, " + name);
        emit("ret r18");
        body_ += ".end\n";
        entryName = wrapper;
        return true;
    }

    bool Lowerer::run(std::string &assembly)
    {
        if (!buildFunctionMap())
            return false;
        if (!validateFunctions())
            return false;

        std::string constants;
        if (!emitGlobals(constants))
            return false;

        for (const IR::Function &function : module_.functions)
        {
            if (function.isDeclaration)
                continue;
            if (function.name.rfind("llvm.", 0) == 0)
                continue;
            if (!lowerFunction(function))
                return false;
        }

        std::string entryName;
        if (!emitEntry(entryName))
            return false;
        if (!emitHelpers())
            return false;

        if (usesConstAddr_)
            importIndex_.emplace("const_addr", 1);
        if (usesMemAlloc_)
            importIndex_.emplace("mem_alloc", 1);

        std::string out;
        out += ".module \"";
        out += TOOL::escapeBytes(moduleName());
        out += "\"\n";
        out += constants;
        for (const auto &item : importIndex_)
            out += ".import " + item.first + " " + std::to_string(item.second) + "\n";
        out += ".entry " + entryName + "\n";
        out += body_;
        out += helpers_;

        assembly = std::move(out);
        return !failed_;
    }

    bool Lowerer::emitHelpers()
    {
        // Helpers are generated lazily while lowering calls; nothing to do here.
        return !failed_;
    }
}

bool IR::lower(const Module &module, const Options &options, std::string &assembly,
               TOOL::Diagnostics &diagnostics)
{
    Lowerer lowerer(module, options, diagnostics);
    return lowerer.run(assembly);
}
