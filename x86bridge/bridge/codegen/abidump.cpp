// abidump: dump the ABI facts the bridge generator needs from one compiled view of the
// Source SDK interface headers.
//
//   abidump --roots roots.txt [--stop stop.txt] [--depth N] --out side.json -- <clang args> tu.cpp
//
// Run it once with the guest flags (i686-pc-windows-msvc, SDK 2013 / Mapbase headers) and
// once with the host flags (arm64-apple-macos, Anniversary headers). For every root class and
// every polymorphic class reachable through method signatures it writes:
//   * the final-overrider set of virtual methods with fully qualified parameter spellings,
//     types classified by kind/size for this target, and calling convention;
//   * on Microsoft targets, each method's vftable location (vfptr offset, slot) taken from
//     clang's MicrosoftVTableContext, and every vftable's slot list;
//   * the non-virtual base subobject offsets;
//   * record layouts (fields, offsets, sizes) for records passed by value or by pointer;
//   * with --calls, each method's machine-level call facts as clang's own code generator
//     classifies them for this target ("call": bytes of stack arguments the callee pops or
//     the caller passes, and how the result comes back: void, eax, edx:eax, st0 or a hidden
//     return pointer). The guest Steam tables (pe/steam_abi.inc) are built from these.
#include "clang/AST/ASTConsumer.h"
#include "clang/AST/ASTContext.h"
#include "clang/AST/DeclCXX.h"
#include "clang/AST/QualTypeNames.h"
#include "clang/AST/RecordLayout.h"
#include "clang/AST/RecursiveASTVisitor.h"
#include "clang/AST/VTableBuilder.h"
#include "clang/Basic/TargetInfo.h"
#include "clang/CodeGen/CGFunctionInfo.h"
#include "clang/CodeGen/CodeGenABITypes.h"
#include "clang/CodeGen/ModuleBuilder.h"
#include "clang/Frontend/CompilerInstance.h"
#include "clang/Frontend/FrontendAction.h"
#include "clang/Tooling/CompilationDatabase.h"
#include "clang/Tooling/Tooling.h"
#include "llvm/IR/CallingConv.h"
#include "llvm/IR/LLVMContext.h"
#include "llvm/Support/FormatVariadic.h"
#include "llvm/Support/JSON.h"
#include "llvm/Support/MemoryBuffer.h"
#include "llvm/Support/TargetSelect.h"
#include "llvm/Support/raw_ostream.h"

#include <deque>
#include <fstream>
#include <map>
#include <set>
#include <string>
#include <vector>

using namespace clang;
namespace json = llvm::json;

namespace {

std::vector<std::string> g_roots;
std::vector<std::string> g_layout_roots;
bool g_canonical_layouts = false;
std::set<std::string> g_stop;
int g_depth = 3;
std::string g_out;
bool g_calls = false;
clang::CodeGenerator *g_codegen = nullptr;

std::vector<std::string> readLines(const std::string &path) {
    std::vector<std::string> lines;
    std::ifstream in(path);
    std::string line;
    while (std::getline(in, line)) {
        auto hash = line.find('#');
        if (hash != std::string::npos) line.erase(hash);
        while (!line.empty() && isspace((unsigned char)line.back())) line.pop_back();
        size_t start = 0;
        while (start < line.size() && isspace((unsigned char)line[start])) ++start;
        line = line.substr(start);
        if (!line.empty()) lines.push_back(line);
    }
    return lines;
}

class Dumper {
public:
    explicit Dumper(ASTContext &ctx) : Ctx(ctx), Policy(ctx.getPrintingPolicy()) {
        Policy.SuppressScope = false;
        Policy.FullyQualifiedName = true;
        Policy.PrintAsCanonical = false;
        Policy.Bool = true;
        Policy.SuppressTagKeyword = true;
        MS = ctx.getTargetInfo().getCXXABI().isMicrosoft();
        if (MS) MSCtx = dyn_cast<MicrosoftVTableContext>(ctx.getVTableContext());
    }

    void run(TranslationUnitDecl *tu) {
        collectRecords(tu);
        std::deque<std::pair<const CXXRecordDecl *, int>> queue;
        for (auto &name : g_roots) {
            auto it = Records.find(name);
            if (it == Records.end()) {
                Missing.push_back(name);
                continue;
            }
            queue.push_back({it->second, 0});
        }
        std::set<const CXXRecordDecl *> seen;
        while (!queue.empty()) {
            auto [rd, depth] = queue.front();
            queue.pop_front();
            if (!seen.insert(rd).second) continue;
            std::vector<const CXXRecordDecl *> refs;
            Interfaces[qualName(rd)] = dumpInterface(rd, refs);
            InterfaceDepth[qualName(rd)] = depth;
            if (depth >= g_depth) continue;
            for (auto *ref : refs)
                if (!seen.count(ref) && !g_stop.count(qualName(ref))) queue.push_back({ref, depth + 1});
        }
        for (auto &name : g_layout_roots) {
            auto it = Records.find(name);
            if (it != Records.end()) requestLayout(it->second);
            else Missing.push_back(name);
        }
        // Layouts of records requested so far, plus the records they contain.
        while (!PendingRecords.empty()) {
            auto *rd = PendingRecords.front();
            PendingRecords.pop_front();
            auto name = g_canonical_layouts ? recordName(rd) : qualName(rd);
            if (Layouts.count(name)) continue;
            Layouts[name] = dumpLayout(rd);
        }
    }

    json::Value result() {
        json::Object root;
        root["target"] = Ctx.getTargetInfo().getTriple().str();
        root["microsoft"] = MS;
        json::Object ifaces;
        for (auto &[name, value] : Interfaces) {
            json::Object copy = value;
            copy["depth"] = InterfaceDepth[name];
            ifaces[name] = std::move(copy);
        }
        root["interfaces"] = std::move(ifaces);
        json::Object layouts;
        for (auto &[name, value] : Layouts) layouts[name] = json::Object(value);
        root["records"] = std::move(layouts);
        json::Array missing;
        for (auto &m : Missing) missing.push_back(m);
        root["missing"] = std::move(missing);
        return json::Value(std::move(root));
    }

private:
    ASTContext &Ctx;
    PrintingPolicy Policy;
    bool MS = false;
    MicrosoftVTableContext *MSCtx = nullptr;
    std::map<std::string, const CXXRecordDecl *> Records;
    std::map<std::string, json::Object> Interfaces;
    std::map<std::string, int> InterfaceDepth;
    std::map<std::string, json::Object> Layouts;
    std::set<std::string> Requested;
    std::deque<const CXXRecordDecl *> PendingRecords;
    std::vector<std::string> Missing;

    std::string qualName(const NamedDecl *d) {
        std::string s;
        llvm::raw_string_ostream os(s);
        d->printQualifiedName(os, Policy);
        return os.str();
    }

    std::string recordName(const CXXRecordDecl *rd) {
        // Include template arguments: print the type.
        return QualType(Ctx.getCanonicalTagType(rd)).getAsString(Policy);
    }

    void collectRecords(DeclContext *dc) {
        for (auto *d : dc->decls()) {
            if (auto *ns = dyn_cast<NamespaceDecl>(d)) {
                collectRecords(ns);
            } else if (auto *ls = dyn_cast<LinkageSpecDecl>(d)) {
                collectRecords(ls);
            } else if (auto *rd = dyn_cast<CXXRecordDecl>(d)) {
                if (rd->isThisDeclarationADefinition() && !rd->getDescribedClassTemplate()) {
                    Records[qualName(rd)] = rd;
                    collectRecords(rd);
                }
            }
        }
    }

    void requestLayout(const RecordDecl *r) {
        auto *rd = dyn_cast<CXXRecordDecl>(r);
        if (!rd || !rd->getDefinition()) return;
        rd = rd->getDefinition();
        if (rd->isDependentType()) return;
        auto name = qualName(rd);
        if (auto *spec = dyn_cast<ClassTemplateSpecializationDecl>(rd)) name = recordName(rd);
        if (!Requested.insert(name).second) return;
        PendingRecords.push_back(rd);
    }

    json::Array typedefChain(QualType qt) {
        json::Array chain;
        QualType cur = qt;
        for (int i = 0; i < 16; ++i) {
            const Type *t = cur.getTypePtr();
            if (auto *td = dyn_cast<TypedefType>(t)) chain.push_back(qualName(td->getDecl()));
            QualType next = cur.getSingleStepDesugaredType(Ctx);
            if (next == cur) break;
            cur = next;
        }
        return chain;
    }

    // Classify a type for this target. `layoutDepth` > 0 requests record layouts.
    json::Object typeInfo(QualType qt, int layoutDepth, std::vector<const CXXRecordDecl *> *refs = nullptr,
                          int ptrDepth = 0) {
        json::Object o;
        o["spelling"] = TypeName::getFullyQualifiedName(qt, Ctx, Policy, false);
        auto td = typedefChain(qt);
        if (!td.empty()) o["typedefs"] = std::move(td);
        QualType c = qt.getCanonicalType();
        o["canon"] = c.getAsString(Policy);
        o["const"] = c.isConstQualified();
        o["volatile"] = c.isVolatileQualified();
        const Type *t = c.getTypePtr();
        auto sizeOf = [&](QualType q) {
            if (q->isIncompleteType() || q->isDependentType()) return json::Value(nullptr);
            return json::Value(int64_t(Ctx.getTypeSizeInChars(q).getQuantity()));
        };
        auto alignOf = [&](QualType q) {
            if (q->isIncompleteType() || q->isDependentType()) return json::Value(nullptr);
            return json::Value(int64_t(Ctx.getTypeAlignInChars(q).getQuantity()));
        };
        if (!t->isVoidType() && !t->isFunctionType() && !t->isReferenceType())
            o["align"] = alignOf(c);
        if (t->isVoidType()) {
            o["kind"] = "void";
        } else if (t->isBooleanType()) {
            o["kind"] = "bool";
            o["size"] = sizeOf(c);
        } else if (auto *et = t->getAs<EnumType>()) {
            o["kind"] = "int";
            o["enum"] = qualName(et->getDecl());
            o["size"] = sizeOf(c);
            o["signed"] = c->isSignedIntegerOrEnumerationType();
        } else if (t->isIntegerType()) {
            o["kind"] = "int";
            o["size"] = sizeOf(c);
            o["signed"] = c->isSignedIntegerType();
            if (t->isWideCharType()) o["wchar"] = true;
            if (t->isCharType()) o["char"] = true;
        } else if (t->isRealFloatingType()) {
            auto bits = Ctx.getTypeSize(c);
            o["kind"] = bits == 32 ? "float" : bits == 64 && !t->isSpecificBuiltinType(BuiltinType::LongDouble) ? "double" : "ldouble";
            o["size"] = sizeOf(c);
        } else if (t->isPointerType() || t->isReferenceType()) {
            QualType pointee = t->getPointeeType();
            o["kind"] = t->isPointerType() ? (pointee->isFunctionType() ? "fnptr" : "ptr")
                                            : (t->isRValueReferenceType() ? "rref" : "ref");
            o["size"] = int64_t(Ctx.getTypeSizeInChars(Ctx.VoidPtrTy).getQuantity());
            if (pointee->isFunctionType()) {
                o["fn"] = fnInfo(pointee->castAs<FunctionType>(), layoutDepth);
            } else if (ptrDepth < 3) {
                // Use the sugared pointee for spelling.
                QualType sugared = qt;
                for (int i = 0; i < 16; ++i) {
                    if (sugared->isPointerType() || sugared->isReferenceType()) break;
                    QualType next = sugared.getSingleStepDesugaredType(Ctx);
                    if (next == sugared) break;
                    sugared = next;
                }
                QualType sp = sugared->isPointerType() || sugared->isReferenceType()
                                  ? sugared->getPointeeType() : pointee;
                o["pointee"] = typeInfo(sp, ptrDepth == 0 || g_canonical_layouts ? layoutDepth : 0,
                                        refs, ptrDepth + 1);
            }
        } else if (auto *rt = t->getAs<RecordType>()) {
            auto *rd = dyn_cast<CXXRecordDecl>(rt->getDecl());
            o["kind"] = "record";
            o["record"] = rd ? recordName(rd) : qualName(rt->getDecl());
            auto *def = rd ? rd->getDefinition() : nullptr;
            o["complete"] = def != nullptr;
            if (def) {
                o["size"] = sizeOf(c);
                o["align"] = alignOf(c);
                o["dynamic"] = def->isDynamicClass();
                o["trivial_copy"] = def->isTriviallyCopyable();
                o["abstract"] = def->isAbstract();
                if (def->isDynamicClass() && refs) refs->push_back(def);
                if (layoutDepth > 0) requestLayout(def);
            }
        } else if (auto *at = Ctx.getAsArrayType(c)) {
            o["kind"] = "array";
            if (auto *cat = dyn_cast<ConstantArrayType>(at)) o["count"] = int64_t(cat->getZExtSize());
            o["element"] = typeInfo(at->getElementType(), layoutDepth, refs, ptrDepth);
            o["size"] = sizeOf(c);
        } else if (t->isMemberPointerType()) {
            o["kind"] = "memptr";
            o["size"] = sizeOf(c);
        } else if (t->isVectorType()) {
            o["kind"] = "simd";
            o["size"] = sizeOf(c);
            o["align"] = alignOf(c);
        } else if (t->isNullPtrType()) {
            o["kind"] = "nullptr";
        } else {
            o["kind"] = "other";
            o["size"] = sizeOf(c);
        }
        return o;
    }

    json::Object fnInfo(const FunctionType *ft, int layoutDepth) {
        json::Object o;
        o["ret"] = typeInfo(ft->getReturnType(), layoutDepth);
        json::Array params;
        if (auto *fp = dyn_cast<FunctionProtoType>(ft)) {
            for (auto p : fp->param_types()) params.push_back(typeInfo(p, layoutDepth));
            o["variadic"] = fp->isVariadic();
        }
        o["params"] = std::move(params);
        o["cc"] = FunctionType::getNameForCallConv(ft->getCallConv()).str();
        return o;
    }

    std::string methodKey(const CXXMethodDecl *md) {
        std::string key = isa<CXXDestructorDecl>(md) ? std::string("~") : md->getNameAsString();
        if (isa<CXXDestructorDecl>(md)) return key;
        key += "(";
        bool first = true;
        for (auto *p : md->parameters()) {
            if (!first) key += ", ";
            first = false;
            key += TypeName::getFullyQualifiedName(p->getType(), Ctx, Policy, false);
        }
        if (md->isVariadic()) key += first ? "..." : ", ...";
        key += ")";
        if (md->isConst()) key += " const";
        return key;
    }

    std::string canonKey(const CXXMethodDecl *md) {
        if (isa<CXXDestructorDecl>(md)) return "~";
        std::string key = md->getNameAsString() + "(";
        bool first = true;
        for (auto *p : md->parameters()) {
            if (!first) key += ", ";
            first = false;
            key += p->getType().getCanonicalType().getAsString(Policy);
        }
        if (md->isVariadic()) key += first ? "..." : ", ...";
        key += ")";
        if (md->isConst()) key += " const";
        return key;
    }

    static const char *accessName(AccessSpecifier a) {
        switch (a) {
        case AS_public: return "public";
        case AS_protected: return "protected";
        case AS_private: return "private";
        default: return "none";
        }
    }

    void addOverridden(const CXXMethodDecl *md, std::set<const CXXMethodDecl *> &hidden) {
        for (auto *o : md->overridden_methods()) {
            if (hidden.insert(o->getCanonicalDecl()).second) addOverridden(o, hidden);
        }
    }

    struct Collected {
        const CXXMethodDecl *md;
        int64_t baseOffset;
    };

    void walk(const CXXRecordDecl *rd, int64_t offset, std::vector<Collected> &out,
              std::set<const CXXMethodDecl *> &hidden, std::set<std::string> &keys, json::Array &bases,
              bool top) {
        if (!top) {
            json::Object b;
            b["name"] = qualName(rd);
            b["offset"] = offset;
            b["dynamic"] = rd->isDynamicClass();
            bases.push_back(std::move(b));
        }
        for (auto *md : rd->methods()) {
            if (!md->isVirtual()) continue;
            addOverridden(md, hidden);
        }
        for (auto *md : rd->methods()) {
            if (!md->isVirtual()) continue;
            if (hidden.count(md->getCanonicalDecl())) continue;
            auto key = methodKey(md);
            // A destructor is one entry however many bases declare one.
            if (!keys.insert(key).second) continue;
            out.push_back({md, offset});
        }
        auto &layout = Ctx.getASTRecordLayout(rd);
        for (auto &base : rd->bases()) {
            auto *brd = base.getType()->getAsCXXRecordDecl();
            if (!brd || !brd->getDefinition()) continue;
            brd = brd->getDefinition();
            if (base.isVirtual()) {
                json::Object b;
                b["name"] = qualName(brd);
                b["virtual"] = true;
                bases.push_back(std::move(b));
                continue;
            }
            walk(brd, offset + layout.getBaseClassOffset(brd).getQuantity(), out, hidden, keys, bases, false);
        }
    }

    // How the target passes this method's arguments and result, from clang's code generator
    // (the same classification clang uses to emit the call). Stack bytes count every argument
    // word not passed in a register, including a hidden return pointer.
    json::Object callFacts(const CXXMethodDecl *md) {
        json::Object o;
        auto &cgm = g_codegen->CGM();
        auto *ftp = md->getType()->castAs<FunctionProtoType>();
        auto &fi = CodeGen::arrangeCXXMethodType(cgm, md->getParent(), ftp, md);
        auto slot = [&](QualType t) { return (Ctx.getTypeSizeInChars(t).getQuantity() + 3) & ~int64_t(3); };
        auto &ri = fi.getReturnInfo();
        auto rt = md->getReturnType();
        int64_t stack = 0;
        std::string ret;
        if (ri.isIndirect() || ri.isInAlloca()) {
            ret = "sret";
            o["sret_size"] = int64_t(Ctx.getTypeSizeInChars(rt).getQuantity());
            if (ri.isIndirect() && !ri.getInReg()) stack += 4;
        } else if (ri.isIgnore() || rt->isVoidType()) {
            ret = "void";
        } else if (rt->isRealFloatingType()) {
            ret = "st0";
        } else {
            ret = Ctx.getTypeSizeInChars(rt).getQuantity() > 4 ? "edx:eax" : "eax";
        }
        // thiscall: the backend's calling convention, not an inreg mark, puts `this` in ECX.
        const bool thisInEcx = fi.getEffectiveCallingConvention() == llvm::CallingConv::X86_ThisCall;
        unsigned index = 0;
        for (auto &arg : fi.arguments()) {
            auto &ai = arg.info;
            const bool self = index++ == 0; // arrangeCXXMethodType puts `this` first
            if (ai.isIgnore() || (self && thisInEcx)) continue;
            if ((ai.isDirect() || ai.isExtend() || ai.isIndirect()) && ai.getInReg()) continue;
            if (self || (ai.isIndirect() && !ai.getIndirectByVal())) stack += 4;
            else stack += slot(md->getParamDecl(index - 2)->getType());
        }
        o["stack"] = stack;
        o["ret"] = ret;
        o["callee_pops"] = fi.getASTCallingConvention() != CC_C && !md->isVariadic();
        return o;
    }

    json::Object dumpInterface(const CXXRecordDecl *rd, std::vector<const CXXRecordDecl *> &refs) {
        json::Object o;
        o["name"] = qualName(rd);
        o["size"] = int64_t(Ctx.getASTRecordLayout(rd).getSize().getQuantity());
        o["dynamic"] = rd->isDynamicClass();
        o["abstract"] = rd->isAbstract();
        o["polymorphic"] = rd->isPolymorphic();
        bool hasVirtualBase = rd->getNumVBases() != 0;
        o["virtual_bases"] = hasVirtualBase;
        if (auto *dtor = rd->getDestructor()) {
            o["dtor_virtual"] = dtor->isVirtual();
            o["dtor_access"] = accessName(dtor->getAccess());
        }
        bool defaultCtor = rd->hasDefaultConstructor() || rd->needsImplicitDefaultConstructor();
        for (auto *ctor : rd->ctors()) {
            if (ctor->isDefaultConstructor() && (ctor->isDeleted() || ctor->getAccess() == AS_private))
                defaultCtor = false;
        }
        o["default_ctor"] = defaultCtor;
        o["final"] = rd->hasAttr<FinalAttr>();
        auto loc = rd->getLocation();
        auto &sm = Ctx.getSourceManager();
        o["file"] = sm.getFilename(sm.getSpellingLoc(loc)).str();
        o["line"] = int64_t(sm.getSpellingLineNumber(loc));

        std::vector<Collected> methods;
        std::set<const CXXMethodDecl *> hidden;
        std::set<std::string> keys;
        json::Array bases;
        walk(rd, 0, methods, hidden, keys, bases, true);
        o["bases"] = std::move(bases);

        json::Array arr;
        for (auto &c : methods) {
            auto *md = c.md;
            json::Object m;
            m["key"] = methodKey(md);
            m["canon_key"] = canonKey(md);
            m["name"] = isa<CXXDestructorDecl>(md) ? std::string("~") : md->getNameAsString();
            m["class"] = qualName(md->getParent());
            m["base_offset"] = c.baseOffset;
            m["access"] = accessName(md->getAccess());
            m["const"] = md->isConst();
            m["variadic"] = md->isVariadic();
            m["pure"] = md->isPureVirtual();
            m["dtor"] = isa<CXXDestructorDecl>(md);
            m["cc"] = FunctionType::getNameForCallConv(md->getType()->castAs<FunctionType>()->getCallConv()).str();
            m["ret"] = typeInfo(md->getReturnType(), 1, &refs);
            json::Array params;
            unsigned index = 0;
            for (auto *p : md->parameters()) {
                json::Object po;
                po["name"] = p->getName().empty() ? ("p" + std::to_string(index)) : p->getNameAsString();
                po["type"] = typeInfo(p->getType(), 1, &refs);
                po["has_default"] = p->hasDefaultArg();
                params.push_back(std::move(po));
                ++index;
            }
            m["params"] = std::move(params);
            auto floc = md->getLocation();
            m["file"] = sm.getFilename(sm.getSpellingLoc(floc)).str();
            m["line"] = int64_t(sm.getSpellingLineNumber(floc));
            // Destructors: the context keeps no location for the deleting destructor (the
            // lookup reads past the map), so generate.py takes it from the vftable layouts.
            if (MSCtx && !hasVirtualBase && !isa<CXXDestructorDecl>(md)) {
                GlobalDecl gd(md);
                auto loc = MSCtx->getMethodVFTableLocation(gd);
                m["this_offset"] = c.baseOffset + loc.VFPtrOffset.getQuantity();
                m["slot"] = int64_t(loc.Index);
            }
            if (g_codegen && !isa<CXXDestructorDecl>(md)) m["call"] = callFacts(md);
            arr.push_back(std::move(m));
        }
        o["methods"] = std::move(arr);

        if (MSCtx && !hasVirtualBase && rd->isDynamicClass()) {
            json::Array tables;
            for (auto &vptr : MSCtx->getVFPtrOffsets(rd)) {
                json::Object t;
                t["offset"] = int64_t(vptr->FullOffsetInMDC.getQuantity());
                auto &layout = MSCtx->getVFTableLayout(rd, vptr->FullOffsetInMDC);
                json::Array slots;
                for (auto &comp : layout.vtable_components()) {
                    switch (comp.getKind()) {
                    case VTableComponent::CK_FunctionPointer:
                        slots.push_back(methodKey(cast<CXXMethodDecl>(comp.getFunctionDecl())));
                        break;
                    case VTableComponent::CK_DeletingDtorPointer:
                        slots.push_back("~");
                        break;
                    case VTableComponent::CK_RTTI:
                        continue;
                    default:
                        slots.push_back(nullptr);
                        break;
                    }
                }
                t["slots"] = std::move(slots);
                tables.push_back(std::move(t));
            }
            o["vftables"] = std::move(tables);
        }
        return o;
    }

    json::Object dumpLayout(const CXXRecordDecl *rd) {
        json::Object o;
        auto &layout = Ctx.getASTRecordLayout(rd);
        o["size"] = int64_t(layout.getSize().getQuantity());
        o["align"] = int64_t(layout.getAlignment().getQuantity());
        o["dynamic"] = rd->isDynamicClass();
        o["trivial_copy"] = rd->isTriviallyCopyable();
        o["union"] = rd->isUnion();
        auto &sm = Ctx.getSourceManager();
        auto loc = rd->getLocation();
        o["file"] = sm.getFilename(sm.getSpellingLoc(loc)).str();
        o["line"] = int64_t(sm.getSpellingLineNumber(loc));
        json::Array bases;
        for (auto &base : rd->bases()) {
            auto *brd = base.getType()->getAsCXXRecordDecl();
            if (!brd || !brd->getDefinition()) continue;
            json::Object b;
            b["name"] = recordName(brd->getDefinition());
            b["offset"] = base.isVirtual() ? int64_t(-1) : int64_t(layout.getBaseClassOffset(brd).getQuantity());
            bases.push_back(std::move(b));
            requestLayout(brd);
        }
        o["bases"] = std::move(bases);
        json::Array fields;
        for (auto *f : rd->fields()) {
            json::Object fo;
            fo["name"] = f->getNameAsString();
            fo["offset_bits"] = int64_t(layout.getFieldOffset(f->getFieldIndex()));
            if (f->isBitField()) fo["bit_width"] = int64_t(f->getBitWidthValue());
            fo["type"] = typeInfo(f->getType(), 1);
            fields.push_back(std::move(fo));
        }
        o["fields"] = std::move(fields);
        return o;
    }
};

class Consumer : public ASTConsumer {
public:
    explicit Consumer(std::unique_ptr<CodeGenerator> gen = nullptr) : Gen(std::move(gen)) {}
    void Initialize(ASTContext &ctx) override {
        if (Gen) Gen->Initialize(ctx);
    }
    void HandleTranslationUnit(ASTContext &ctx) override {
        g_codegen = Gen.get();
        Dumper d(ctx);
        d.run(ctx.getTranslationUnitDecl());
        std::error_code ec;
        llvm::raw_fd_ostream os(g_out, ec);
        if (ec) {
            llvm::errs() << "cannot write " << g_out << "\n";
            return;
        }
        os << llvm::formatv("{0:1}", d.result()) << "\n";
        g_codegen = nullptr;
    }

private:
    std::unique_ptr<CodeGenerator> Gen;
};

class Action : public ASTFrontendAction {
protected:
    std::unique_ptr<ASTConsumer> CreateASTConsumer(CompilerInstance &ci, StringRef) override {
        if (!g_calls) return std::make_unique<Consumer>();
        return std::make_unique<Consumer>(CreateLLVMCodeGen(ci, "abidump", LLVM));
    }

private:
    llvm::LLVMContext LLVM;
};

} // namespace

int main(int argc, const char **argv) {
    // MS inline asm in the SDK headers needs the x86 asm parser.
    llvm::InitializeAllTargetInfos();
    llvm::InitializeAllTargetMCs();
    llvm::InitializeAllAsmParsers();
    int dashdash = -1;
    for (int i = 1; i < argc; ++i) {
        std::string a = argv[i];
        if (a == "--") { dashdash = i; break; }
        if (a == "--roots" && i + 1 < argc) g_roots = readLines(argv[++i]);
        else if (a == "--canonical-layouts") g_canonical_layouts = true;
        else if (a == "--calls") g_calls = true;
        else if (a == "--layout-roots" && i + 1 < argc) g_layout_roots = readLines(argv[++i]);
        else if (a == "--stop" && i + 1 < argc) for (auto &s : readLines(argv[++i])) g_stop.insert(s);
        else if (a == "--depth" && i + 1 < argc) g_depth = atoi(argv[++i]);
        else if (a == "--out" && i + 1 < argc) g_out = argv[++i];
        else { llvm::errs() << "unknown option " << a << "\n"; return 2; }
    }
    if (dashdash < 0 || g_out.empty()) {
        llvm::errs() << "usage: abidump --roots F [--stop F] [--depth N] [--calls] --out F -- <clang args> tu.cpp\n";
        return 2;
    }
    std::vector<std::string> args(argv + dashdash + 1, argv + argc);
    if (args.empty()) return 2;
    std::string source = args.back();
    args.pop_back();
    args.insert(args.begin(), "clang++");
    args.push_back("-fsyntax-only");
    args.push_back(source);
    auto buffer = llvm::MemoryBuffer::getFile(source);
    if (!buffer) { llvm::errs() << "cannot read " << source << "\n"; return 2; }
    std::vector<std::string> toolArgs(args.begin() + 1, args.end() - 1);
    toolArgs.erase(std::remove(toolArgs.begin(), toolArgs.end(), "-fsyntax-only"), toolArgs.end());
    bool ok = clang::tooling::runToolOnCodeWithArgs(std::make_unique<Action>(), (*buffer)->getBuffer(), toolArgs,
                                                    source, "clang++");
    return ok ? 0 : 1;
}
