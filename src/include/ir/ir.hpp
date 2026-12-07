#pragma once
// Textual LLVM-IR subset model and the two public entry points used by the
// moteir tool and its tests. The translator emits Mote Assembly (.mta) text;
// it does not link LLVM and never emits .mbc directly.

#include <cstdint>
#include <map>
#include <memory>
#include <span>
#include <string>
#include <vector>

#include "common/diagnostics.hpp"
#include "common/types.hpp"

namespace IR
{
    // The parser accepts one .ll file up to this size. Keep in step with the
    // assembler's input cap so generated text stays within its limits too.
    inline constexpr qword MAX_SOURCE_BYTES = 64ull << 20;
    inline constexpr int MAX_TYPE_DEPTH = 64;
    inline constexpr int MAX_CALL_ARITY = 16;
    inline constexpr int FIRST_SSA_REGISTER = 18; // r0-r15 args, r16-r17 temps
    inline constexpr int MAX_SSA_REGISTERS = 256 - FIRST_SSA_REGISTER;

    enum class TypeKind
    {
        Void,
        Int,
        Float,
        Double, // double/half/fp128/... : parsed, rejected by the lowerer
        Pointer,
        Array,
        Struct,
        Vector,
        Function,
        Label,
        Metadata,
        Opaque
    };

    struct Type;
    using TypePtr = std::shared_ptr<Type>;

    struct Type
    {
        TypeKind kind = TypeKind::Void;
        unsigned bits = 0;          // Int
        bool packed = false;        // Struct
        TypePtr element;            // Pointer pointee / Array element
        std::uint64_t count = 0;    // Array / Vector
        std::vector<TypePtr> fields; // Struct
        std::vector<TypePtr> parameters; // Function
        TypePtr result;             // Function
        bool vararg = false;        // Function
    };

    struct Value
    {
        enum class Kind
        {
            Local,
            Global,
            Int,
            Float,
            Null,
            Undef,
            Zero,
            String,
            Aggregate,
            Gep
        };

        Kind kind = Kind::Local;
        std::string name;             // Local / Global
        std::uint64_t intBits = 0;    // Int (32-bit two's complement in low bits)
        std::uint32_t floatBits = 0;  // Float (binary32 bit pattern)
        std::string bytes;            // String (c"...")
        std::vector<Value> elements;  // Aggregate
        TypePtr sourceType;           // Gep source element type
        std::string baseGlobal;       // Gep base, when it is a global
        bool hasBaseGlobal = false;   // Gep: false means base address zero
        std::vector<Value> indices;   // Gep indices
        TOOL::SourcePosition position;
    };

    struct Incoming
    {
        Value value;
        std::string block;
    };

    struct Instruction
    {
        enum class Op
        {
            Unsupported,
            Alloca,
            Load,
            Store,
            GetElementPtr,
            Add,
            Sub,
            Mul,
            SDiv,
            UDiv,
            SRem,
            URem,
            And,
            Or,
            Xor,
            Shl,
            LShr,
            AShr,
            FAdd,
            FSub,
            FMul,
            FDiv,
            FNeg,
            ICmp,
            FCmp,
            Trunc,
            ZExt,
            SExt,
            BitCast,
            PtrToInt,
            IntToPtr,
            SIToFP,
            FPToSI,
            Phi,
            Select,
            Call,
            Ret,
            Br,
            Switch,
            Unreachable,
            Freeze
        };

        Op op = Op::Unsupported;
        std::string unsupported;      // original opcode for diagnostics
        TypePtr type;                 // operand/result type
        TypePtr resultType;           // conversion target type
        std::string result;           // %name, empty for void
        std::vector<Value> operands;
        std::string predicate;        // icmp/fcmp
        std::vector<Incoming> incoming; // phi
        std::string callee;           // call target (@name) or empty
        bool callIndirect = false;
        bool callVararg = false;
        std::vector<std::string> labels; // br: true/false (or single)
        std::vector<std::pair<Value, std::string>> cases; // switch
        std::string defaultLabel;      // switch
        TOOL::SourcePosition position;
    };

    struct BasicBlock
    {
        std::string name;
        std::vector<Instruction> instructions;
        TOOL::SourcePosition position;
    };

    struct Parameter
    {
        TypePtr type;
        std::string name;
        TOOL::SourcePosition position;
    };

    struct Function
    {
        std::string name;
        TypePtr returnType;
        std::vector<Parameter> parameters;
        bool vararg = false;
        bool isDeclaration = false;
        bool internalLinkage = false;
        std::vector<BasicBlock> blocks;
        std::map<std::string, TypePtr> localTypes;
        TOOL::SourcePosition position;
    };

    struct Global
    {
        std::string name;
        TypePtr type;
        Value initializer;
        bool isConstant = false;
        TOOL::SourcePosition position;
    };

    struct Module
    {
        std::string sourceName;
        bool hasDataLayout = false;
        unsigned pointerBits = 32;
        std::vector<Global> globals;
        std::vector<Function> functions;
    };

    struct Options
    {
        std::string entry = "main";
        std::string moduleName;
    };

    // Parses textual LLVM IR into the subset model. Returns false and reports
    // E050/E051 diagnostics on malformed or unsupported input.
    bool parse(std::span<const byte> source, Module &module, TOOL::Diagnostics &diagnostics);

    // Lowers a parsed module to Mote Assembly text. Returns false and reports
    // E051..E057 on unsupported semantics.
    bool lower(const Module &module, const Options &options, std::string &assembly,
               TOOL::Diagnostics &diagnostics);

    // Structural type helpers shared by the parser and lowerer.
    bool sameType(const TypePtr &left, const TypePtr &right);
    qword sizeOf(const TypePtr &type);   // 0 for unsupported/opaque
    qword alignOf(const TypePtr &type);  // 1 minimum
}
