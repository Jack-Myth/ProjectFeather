// Included beside the private parser AST and emitter.
class ClassAnalysis {
    struct Method {
        FunctionAst* Ast;
        std::uint32_t Body;
        std::string Owner;
    };
    struct Type {
        ClassAst* Ast;
        std::uint32_t Index;
        enum { Pending, Visiting, Ready } State = Pending;
        std::vector<std::string> Supertypes;
        bool Erased = false;
        std::map<std::string, Method> Methods;
        std::map<std::string, std::string> Fields;
    };
    using Scope = std::unordered_map<std::string, std::string>;
    std::map<std::string, Type> Views;
    std::vector<std::unique_ptr<FunctionAst>> Signatures;
    // A generic view may be created before its method body has inferred a result.
    std::map<FunctionAst*, std::pair<Method*, std::string>> PendingSpecializations;
    std::vector<std::pair<Method, FunctionAst*>> Overrides;
    std::vector<std::string> Parameters;
    bool NativeDeclarations;
    ProgramAst& Ast;
    Module& Program;
    std::map<std::string, Type> Types;
    using DefinitionKey = std::tuple<bool, std::array<std::uint8_t,16>, std::string, std::string, std::uint64_t>;
    std::map<DefinitionKey, std::string> Definitions;
    decltype(Module::ClassAliases) Aliases;
    std::set<std::pair<std::string, std::string>> UsedMethods;
    std::set<std::string> Complete;
    std::set<std::string> UsedEnums;
    std::vector<Type*> ApiTypes;
    std::string Canonical(const std::string& Name) const {
        auto It = Aliases.find(Name);
        return It == Aliases.end() ? Name : It->second.first;
    }
    void Normalize(std::string& Text) const {
        Text = MapTypeNames(Text, [&](const std::string& Name) {
            if (Name.ends_with('?')) return Canonical(Name.substr(0, Name.size()-1)) + "?";
            return Canonical(Name);
        });
    }
    void NormalizeFunction(FunctionAst& F) {
        for (auto& P : F.ParameterTypes) Normalize(P);
        Normalize(F.ReturnType); Normalize(F.RestType);
        if (F.Body) NormalizeNode(*F.Body);
    }
    void NormalizeNode(Node& N) {
        if (Aliases.empty()) return;
        DepthGuard Guard(Depth, N.At);
        Normalize(N.Type); Normalize(N.TypeArguments);
        if (N.Function) NormalizeFunction(*N.Function);
        for (auto& Child : N.Children) NormalizeNode(*Child);
    }
    void Allocate(Type& T) {
        if (T.Index != UINT32_MAX) return;
        if (Program.Classes.size() > UINT16_MAX) Fail(T.Ast->At, "too many class records");
        T.Index = static_cast<unsigned>(Program.Classes.size());
        auto& C = Program.Classes.emplace_back();
        C.Name = T.Ast->At.Text; C.Interface = T.Ast->Interface;
        C.Signature.emplace().Parameters = T.Ast->TypeParameters;
    }
    void Retain(const std::string& Text, bool Api = false) {
        std::string_view Rest(Text);
        while (!Rest.empty()) {
            auto Part = TakeTypeToken(Rest);
            if (Part.ends_with('?')) Part.remove_suffix(1);
            std::string Name(Part);
            if (Enums.contains(Name)) UsedEnums.insert(Name);
            auto It = Types.find(Name);
            if (It != Types.end()) {
                Allocate(It->second);
                if (Api && Complete.insert(It->first).second) ApiTypes.push_back(&It->second);
            }
        }
    }
    void RetainSignature(const FunctionAst& F, bool Api = false) {
        for (const auto& P : F.ParameterTypes) Retain(P, Api);
        Retain(F.RestType, Api); Retain(F.ReturnType, Api);
    }
    std::set<std::string> OpenClasses;
    std::set<std::pair<std::string, std::string>> Overridden;
    std::unordered_map<std::string, FunctionAst*> Functions;
    std::map<std::string, FunctionAst> ImportedFunctions;
    struct FunctionImport {
        std::string Alias, Name;
        std::uint16_t Target;
        std::uint64_t Fingerprint;
        bool ProvenResult;
        std::optional<std::uint16_t> Slot;
    };
    std::map<std::string, FunctionImport> ImportRefs;
    std::map<std::string, const EnumLayout*> Enums;
    Scope Globals, ImportedValues, ImportedVariables;
    std::unordered_set<std::string> PublicTypes, TypeAliases;
    std::vector<Scope> Scopes;
    std::string ReturnType;
    ClassAst* CurrentClass = nullptr;
    FunctionAst* CurrentFunction = nullptr;
    Node* BaseInitializer = nullptr;

    // Any exported descendant can introduce another override in an importing module.
    void AnalyzeDispatch() {
        for (const auto& [Name, T] : Types) {
            if (T.Ast->Interface || T.Ast->NativeModule || !T.Ast->Alias.empty()) continue;
            const bool Exported = std::ranges::find(Ast.Exports, Name.substr(0, Name.find('.'))) != Ast.Exports.end();
            if (Exported) OpenClasses.insert(Name);
            for (const auto& Super : Program.Classes[T.Index].Supertypes) {
                if (Exported) OpenClasses.insert(Super);
                for (const auto& M : T.Ast->Methods)
                    if (M.Override) Overridden.emplace(Super, M.Name);
            }
        }
    }
    bool FixedDispatch(const Type& T, const std::string& Name) const {
        const auto& C = *T.Ast;
        return !C.Interface && !C.NativeModule && C.Alias.empty() &&
               !OpenClasses.contains(C.At.Text) && !Overridden.contains({C.At.Text, Name});
    }

    void CheckAccess(const Token& At, const MemberAccess& Access) const {
        for (auto Owner = CurrentClass ? CurrentClass->At.Text : std::string{}; !Owner.empty();) {
            if (SameType(Owner, Access.Owner)) return;
            if (Access.Level == Visibility::Protected) {
                // Signature checks precede layout construction. Imported declarations
                // already contain the flattened list of their ancestors.
                std::unordered_set<std::string> Seen;
                for (auto Name = Owner; Types.contains(Name) && Seen.insert(Name).second;) {
                    const auto& Decl = *Types.at(Name).Ast;
                    if (std::ranges::any_of(Decl.ImportedSupers, [&](const auto& P) {
                        return SameType(BaseName(P), Access.Owner);
                    })) return;
                    Name = BaseName(Decl.Parent);
                    if (SameType(Name, Access.Owner)) return;
                }
            }
            auto Dot = Owner.rfind('.');
            if (Dot == Owner.npos) break;
            Owner.resize(Dot);
        }
        Fail(At, Access.Level == Visibility::Private ? "private member access" : "protected member access");
    }
    void UseMethod(Type& T, const std::string& Name) {
        auto It = T.Methods.find(Name);
        if (It == T.Methods.end()) return;
        auto& Owner = Types.at(It->second.Owner);
        if (Owner.Ast->Alias.empty()) return;
        RetainSignature(*It->second.Ast);
        UsedMethods.emplace(Owner.Ast->At.Text, Name);
        auto& M = Owner.Methods.at(Name);
        if (!Owner.Ast->NativeModule && !Owner.Ast->Interface && M.Body == UINT32_MAX) {
            M.Body = Prototype();
            Program.Constants[M.Body].Type = Constant::Kind::ImportedMethod;
            auto& Layout = Program.Classes[Owner.Index];
            if (Name == "#ctor") Layout.Constructor = M.Body;
            else (M.Ast->Static ? Layout.StaticMethods : Layout.Methods)[Name] = M.Body;
        }
        It->second.Body = M.Body;
    }
    void CheckMember(const Token& At, Type& T, const std::string& Name) {
        const auto& Access = Program.Classes[T.Index].Access;
        if (auto It = Access.find(Name); It != Access.end()) CheckAccess(At, It->second);
        UseMethod(T, Name);
    }
    void CheckNested(const Token& At, std::string Name) const {
        for (auto Dot = Name.rfind('.'); Dot != Name.npos; Dot = Name.rfind('.')) {
            auto Member = Name.substr(Dot + 1);
            Name.resize(Dot);
            if (auto T = Types.find(Name); T != Types.end()) {
                const auto& Access = T->second.Ast->Access;
                if (auto It = Access.find(Member); It != Access.end()) CheckAccess(At, It->second);
            }
        }
    }
    // A body with a complete parameter list can determine its own result.
    struct ReturnInference {
        std::optional<std::string> Type;
        bool Ambiguous = false;
    };
    ReturnInference* Inferred = nullptr;
    std::unordered_set<FunctionAst*> AnalyzedFunctions;
    std::size_t Depth = 0;
    struct MethodWrapper {
        std::uint32_t Id;
        FunctionAst Body;
        const FunctionAst* Method;
        Node* Dispatch;
    };
    std::vector<MethodWrapper> Wrappers;

    static std::string LiteralType(const Value& Input) {
        switch (Input.GetType()) {
        case ValueType::Bool: return "bool";
        case ValueType::Byte: return "byte";
        case ValueType::Number: return "number";
        case ValueType::String: return "string";
        case ValueType::Null: return "null";
        default: throw std::logic_error("unsupported source literal");
        }
    }
    static std::string BaseName(const std::string& Name) {
        return Name.substr(0, Name.find('<'));
    }
    static std::vector<std::string> Arguments(const std::string& Name) {
        auto Open = Name.find('<');
        if (Open == Name.npos) return {};
        // Reuse the balanced signature-list parser for the outer argument list.
        return FunctionType::Parse("(" + Name.substr(Open + 1, Name.size() - Open - 2) + ")->void").Parameters;
    }
    static std::string Substitute(const std::string& Name, std::span<const std::string> Params, const std::vector<std::string>& Args) {
        return MapTypeNames(Name, [&](const auto& T) {
            auto I = std::ranges::find(Params, T);
            if (I == Params.end()) return T;
            return Args.empty() ? std::string("dynamic") : Args.at(I - Params.begin());
        });
    }
    Type& View(const std::string& Name) {
        auto& Base = Types.at(BaseName(Name));
        Build(Base);
        if (Base.Ast->TypeParameters.empty()) return Base;
        auto [It, New] = Views.try_emplace(Name, Base);
        if (!New) return It->second;
        auto Args = Arguments(Name);
        auto Sub = [&](const auto& S) { return Substitute(S, Base.Ast->TypeParameters, Args); };
        auto& V = It->second;
        for (auto& P : V.Supertypes) P = Sub(P);
        for (auto& [_, Field] : V.Fields) Field = Sub(Field);
        for (auto& [_, M] : V.Methods) {
            const auto& F = *M.Ast;
            auto& S = *Signatures.emplace_back(std::make_unique<FunctionAst>());
            S.Name = F.Name;
            S.Static = F.Static;
            S.NativeParameters = F.NativeParameters;
            S.Parameters = F.Parameters;
            S.ReferenceParameters = F.ReferenceParameters;
            S.Defaults = F.Defaults;
            for (const auto& P : F.ParameterTypes) S.ParameterTypes.push_back(Sub(P));
            S.RestType = Sub(F.RestType);
            S.ReturnType = Sub(F.ReturnType);
            if (S.ReturnType.empty()) PendingSpecializations.emplace(&S, std::pair{&Base.Methods.at(S.Name), Name});
            M.Ast = &S;
        }
        return V;
    }
    void ResolveMethodResult(Method& M) {
        if (!M.Ast->ReturnType.empty()) return;
        if (auto It = PendingSpecializations.find(M.Ast); It != PendingSpecializations.end()) {
            auto& [Template, Instance] = It->second;
            ResolveMethodResult(*Template);
            auto& Params = Types.at(BaseName(Instance)).Ast->TypeParameters;
            M.Ast->ReturnType = Substitute(Template->Ast->ReturnType, Params, Arguments(Instance));
        } else {
            AnalyzeNamed(*M.Ast, Types.at(M.Owner).Ast);
            if (M.Ast->ReturnType.empty()) Fail(M.Ast->At, "recursive method requires a result type");
        }
    }
    std::string Read(Node& N, const std::string& Type, bool Checked) {
        if (Type.empty()) Fail(N.At, "cannot infer method result; specify a return type");
        if (Checked && Type != "dynamic" && Type != "void") {
            N.ReadContract = Contract(Type);
        }
        return Type;
    }
    bool SameType(const std::string& A, const std::string& B) const {
        if (A == B) return true;
        if (A.starts_with("byref ") && B.starts_with("byref ")) return SameType(A.substr(6), B.substr(6));
        if (A.starts_with("(") && B.starts_with("(")) {
            auto Left = FunctionType::Parse(A), Right = FunctionType::Parse(B);
            if (Left.Parameters.size() != Right.Parameters.size() || !SameType(Left.Result, Right.Result)) {
                return false;
            }
            for (std::size_t I = 0; I < Left.Parameters.size(); ++I) {
                if (!SameType(Left.Parameters[I], Right.Parameters[I])) {
                    return false;
                }
            }
            return true;
        }
        if (A.find('<') != A.npos || B.find('<') != B.npos) {
            auto L = Arguments(A), R = Arguments(B);
            if (!SameType(BaseName(A), BaseName(B))) return false;
            if (L.empty()) L.resize(R.size(), "dynamic");
            if (R.empty()) R.resize(L.size(), "dynamic");
            return L.size() == R.size() && std::equal(L.begin(), L.end(), R.begin(),
                [&](const auto& X, const auto& Y) { return SameType(X, Y); });
        }
        // Two import aliases can name the same enum. Compare the original declaration.
        if (Enums.contains(A) && Enums.contains(B)) {
            const auto& L = *Enums.at(A);
            const auto& R = *Enums.at(B);
            return !L.DefinitionPath.empty() && L.DefinitionPath == R.DefinitionPath &&
                   L.DefinitionName == R.DefinitionName;
        }
        auto L = Types.find(A), R = Types.find(B);
        if (L == Types.end() || R == Types.end()) return false;
        const auto& Left = *L->second.Ast;
        const auto& Right = *R->second.Ast;
        if (Left.NativeModule || Right.NativeModule) return Left.NativeModule == Right.NativeModule && Left.DefinitionName == Right.DefinitionName;
        return !Left.DefinitionPath.empty() && Left.DefinitionPath == Right.DefinitionPath &&
            Left.DefinitionName == Right.DefinitionName && Left.DefinitionFingerprint == Right.DefinitionFingerprint;
    }
    bool SameSignature(const FunctionAst& A, const FunctionAst& B) const {
        if (A.ParameterTypes.size() != B.ParameterTypes.size() || !SameType(A.ReturnType, B.ReturnType) ||
            !SameType(A.RestType, B.RestType)) return false;
        for (std::size_t I = 0; I < A.ParameterTypes.size(); ++I)
            if (A.ReferenceParameters.contains(A.Parameters[I]) != B.ReferenceParameters.contains(B.Parameters[I]) || !SameType(A.ParameterTypes[I], B.ParameterTypes[I])) return false;
        for (std::size_t I = 0; I < A.Defaults.size(); ++I) {
            if (A.Defaults[I].has_value() != B.Defaults[I].has_value()) return false;
            if (A.Defaults[I] && !A.Defaults[I]->Equals(*B.Defaults[I])) return false;
        }
        return true;
    }
    std::uint32_t Prototype() {
        if (Program.Constants.size() >= 65536) throw std::invalid_argument("too many method constants");
        return Program.AddFunction(std::make_shared<FunctionPrototype>());
    }
    std::uint32_t MakeWrapper(const ClassAst& Owner, const FunctionAst& Method) {
        FunctionAst Wrapper;
        Wrapper.At = Method.At;
        Wrapper.Name = Owner.At.Text + "." + Method.Name + ".Invoke";
        Wrapper.Parameters = Method.Parameters;
        Wrapper.ReferenceParameters = Method.ReferenceParameters;
        Wrapper.Defaults = Method.Defaults;
        Wrapper.ParameterTypes = Method.ParameterTypes;
        Wrapper.ParameterTypes.insert(Wrapper.ParameterTypes.begin(), Owner.At.Text);
        Wrapper.ReturnType = Method.ReturnType;
        Wrapper.RestType = Method.RestType;
        Wrapper.Parameters.insert(Wrapper.Parameters.begin(), "this");
        Wrapper.Defaults.insert(Wrapper.Defaults.begin(), std::nullopt);
        Wrapper.Body = Make(NodeKind::Block, Method.At);
        auto Return = Make(NodeKind::Return, Method.At);
        auto Call = Make(NodeKind::VirtualCall, Method.At);
        Call->Name = Method.Name;
        if (!Owner.NativeModule) Call->FixedOwner = static_cast<std::uint16_t>(Types.at(Owner.At.Text).Index);
        for (const auto& Param : Wrapper.Parameters) {
            auto Arg = Make(NodeKind::Name, Method.At);
            Arg->Name = Param; Arg->ByRef = Arg->CheckedRef = Method.ReferenceParameters.contains(Param);
            Call->Children.push_back(std::move(Arg));
        }
        auto* Dispatch = Call.get();
        Return->Children.push_back(std::move(Call));
        Wrapper.Body->Children.push_back(std::move(Return));
        auto Index = Prototype();
        Wrappers.push_back({Index, std::move(Wrapper), &Method, Dispatch});
        return Index;
    }
    // Keep the expressions for cycle checks after calls have resolved to constructors.
    std::map<std::string, std::vector<const Node*>> FieldExpressions;
    void CheckFieldCycles() {
        std::map<std::string, bool> Complete;
        auto Visit = [&](auto&& Visit, const std::string& Name, const Token& At) -> void {
            DepthGuard Guard(Depth, At);
            auto [It, New] = Complete.emplace(Name, false);
            if (!New) {
                if (!It->second) Fail(At, "recursive field construction of " + Name);
                return;
            }
            const auto& C = *Types.at(Name).Ast;
            if (!C.Parent.empty()) Visit(Visit, BaseName(C.Parent), C.At);
            // Only follow unconditional allocations, including constructor arguments
            // and literal members. Leave conditional code and function bodies alone.
            auto Walk = [&](auto&& Walk, const Node& N) -> void {
                if (N.Kind == NodeKind::Construct) Visit(Visit, Program.Classes[N.Index].Name, N.At);
                else if (N.Kind != NodeKind::Object && N.Kind != NodeKind::ArrayLiteral) return;
                for (const auto& Child : N.Children) Walk(Walk, *Child);
            };
            if (auto F = FieldExpressions.find(Name); F != FieldExpressions.end())
                for (auto* Expr : F->second) Walk(Walk, *Expr);
            It->second = true;
        };
        for (const auto& [Name, Exprs] : FieldExpressions) Visit(Visit, Name, Exprs.front()->At);
    }
    // Lower per-instance expressions to this.field assignments, reusing normal
    // constructor checks, generic binding and exception handling.
    void PrepareFieldInitializer(ClassAst& C, Node& Field) {
        if (C.NativeModule || Field.Children.empty()) return;
        auto& Init = *Field.Children.front();
        if (Init.Kind == NodeKind::Object) {
            if (Field.Type.empty()) Field.Type = "object";
        } else if (Init.Kind == NodeKind::Call) {
            auto& Target = *Init.Children.front();
            if (Target.Kind != NodeKind::Name && Target.Kind != NodeKind::Member)
                Fail(Init.At, "field initializer requires a class constructor");
            auto Type = Analyze(Target);
            if (!Type.starts_with("#") || !Types.contains(BaseName(Type.substr(1))))
                Fail(Init.At, "field initializer requires a class constructor");
            if (Field.Type.empty()) Field.Type = Type.substr(1);
        } else return;

        FieldExpressions[C.At.Text].push_back(&Init);
        auto Self = Make(NodeKind::Name, Field.At);
        Self->Name = "this";
        auto Key = Make(NodeKind::Literal, Field.At);
        Key->Literal = Value::String(Field.Name);
        auto Member = Make(NodeKind::Member, Field.At);
        Member->At.Kind = TokenKind::Dot;
        Member->Children.push_back(std::move(Self));
        Member->Children.push_back(std::move(Key));
        auto Store = Make(NodeKind::Assign, Field.At);
        Store->Operator = TokenKind::Assign;
        Store->Children.push_back(std::move(Member));
        Store->Children.push_back(std::move(Field.Children.front()));
        Field.Children.clear();
        auto Statement = Make(NodeKind::Expression, Field.At);
        Statement->Children.push_back(std::move(Store));
        C.FieldInitializers.push_back(std::move(Statement));
    }
    void Build(Type& T) {
        if (T.State == Type::Ready) return;
        Allocate(T);
        auto& Decl = *T.Ast;
        auto* Enclosing = std::exchange(CurrentClass, &Decl);
        DepthGuard Guard(Depth, Decl.At);
        if (T.State == Type::Visiting) Fail(Decl.At, "inheritance cycle");
        T.State = Type::Visiting;
        auto& Layout = Program.Classes[T.Index];
        Layout.NativeModule = Decl.NativeModule;
        Layout.DirectParent = Decl.Alias.empty() ? BaseName(Decl.Parent) : Decl.ImportedParent;
        Layout.InheritedFields = Decl.ImportedPrefix;
        Layout.DeclaredMethods = Decl.ImportedMethodOrder;
        T.Supertypes = Decl.ImportedSupers;
        T.Erased = !Decl.TypeParameters.empty();
        for (auto& P : Decl.ImportedSupers) {
            Layout.Supertypes.push_back(BaseName(P));
            if (P.find('<') != P.npos) T.Erased = true;
        }
        Layout.DefinitionPath = Decl.DefinitionPath; Layout.DefinitionName = Decl.DefinitionName;
        Layout.DefinitionFingerprint = Decl.DefinitionFingerprint;
        Layout.ImportAlias = Decl.Alias; Layout.ImportName = Decl.ImportedName; Layout.ImportFingerprint = Decl.Fingerprint;
        bool NeedsConstructor = !Decl.FieldInitializers.empty();
        if (!Decl.Parent.empty()) {
            auto It = Types.find(BaseName(Decl.Parent));
            if (It == Types.end() || It->second.Ast->Interface || It->second.Ast->NativeModule != Decl.NativeModule) Fail(Decl.At, "expected parent class");
            Build(It->second);
            for (const auto& [Name, M] : It->second.Methods) UseMethod(It->second, Name);
            const auto& Base = Program.Classes[It->second.Index];
            Layout.Access = Base.Access;
            Layout.Access.erase("#ctor");
            Layout.Fields = Base.Fields;
            Layout.InheritedFields = static_cast<unsigned>(Base.Fields.size());
            Layout.Methods = Base.Methods;
            Layout.StaticMethods = Base.StaticMethods;
            Layout.Supertypes = Base.Supertypes;
            Layout.Supertypes.push_back(BaseName(Decl.Parent));
            auto& Parent = View(Decl.Parent);
            T.Erased |= Parent.Erased;
            T.Supertypes = Parent.Supertypes;
            T.Supertypes.push_back(Decl.Parent);
            T.Methods = Parent.Methods;
            T.Methods.erase("#ctor");
            NeedsConstructor |= Parent.Methods.contains("#ctor");
            T.Fields = Parent.Fields;
        }
        if (NeedsConstructor && !std::ranges::any_of(Decl.Methods, [](const auto& M) { return M.Name == "#ctor"; })) {
            auto& M = Decl.Methods.emplace_back();
            M.Name = "#ctor"; M.At = Decl.At; M.ReturnType = "void";
            M.Body = Make(NodeKind::Block, M.At);
        }
        for (const auto& [Name, Access] : Decl.Access) Layout.Access[Name] = Access;
        Layout.Fields.insert(Layout.Fields.end(), Decl.ImportedFields.begin(), Decl.ImportedFields.end());
        for (const auto& F : Decl.Fields) {
            if (!Decl.Alias.empty()) {
                T.Fields.emplace(F->Name, F->Type);
                continue;
            }
            if (T.Fields.contains(F->Name) || T.Methods.contains(F->Name)) Fail(F->At, "duplicate inherited field");
            Value Default;
            std::string InitialType;
            auto Initializer = F->Children.empty() ? FieldDefault::Implicit : FieldDefault::Literal;
            if (!F->Children.empty()) {
                auto& Init = *F->Children.front();
                if (Init.Kind == NodeKind::Member) InitialType = Analyze(Init);
                if (Init.Kind == NodeKind::Unary && Init.Operator == TokenKind::Minus && Init.Children[0]->Kind == NodeKind::Literal &&
                    Init.Children[0]->Literal.IsNumeric()) {
                    Init.Literal = Value::Number(-Init.Children[0]->Literal.AsNumber()); Init.Kind = NodeKind::Literal;
                } else if (Init.Kind == NodeKind::Byte && Init.Children[0]->Kind == NodeKind::Literal &&
                           Init.Children[0]->Literal.IsNumeric()) {
                    try { Init.Literal = Value::Byte(Init.Children[0]->Literal.AsNumber()); }
                    catch (const std::exception&) { Fail(Init.At, "invalid byte field initializer"); }
                    Init.Kind = NodeKind::Literal;
                }
                if (Init.Kind == NodeKind::ArrayLiteral && Init.Children.empty() &&
                    (F->Type.starts_with("Array<") || F->Type == "Array")) {
                    Initializer = FieldDefault::EmptyArray;
                    InitialType = F->Type;
                } else if (Init.Kind != NodeKind::Literal) Fail(F->At, "field initializer requires a literal");
                Default = F->Children.front()->Literal;
            }
            if (F->Children.empty()) {
                if (Enums.contains(F->Type)) Default = Value::Number(Enums.at(F->Type)->Entries.front().Value);
                if (F->Type == "number") Default = Value::Number(0);
                if (F->Type == "bool") Default = Value::Bool(false);
                if (F->Type == "byte") Default = Value::Byte(0);
                if (F->Type == "string") Default = Value::String("");
            }
            if (F->Type.empty() && Default.GetType() == ValueType::Null)
                Fail(F->At, "cannot infer field type for " + F->Name);
            if (InitialType.empty()) InitialType = LiteralType(Default);
            auto Name = F->Type.empty() ? InitialType : F->Type;
            if (Enums.contains(Name) && InitialType == "number" &&
                std::ranges::any_of(Enums.at(Name)->Entries,
                                    [&](const auto& Entry) { return Entry.Value == Default.AsNumber(); })) {
                InitialType = Name;
            }
            if (!F->Children.empty() && Name != "dynamic" && !SameType(Name, InitialType) &&
                !(InitialType == "null" && Assignable(Name, InitialType))) {
                Fail(F->At, "field initializer type mismatch");
            }
            T.Fields.emplace(F->Name, Name);
            if (!Decl.NativeModule)
                Layout.Fields.push_back({F->Name, EraseType(Name, Decl.TypeParameters), std::move(Default), {}, Initializer});
        }
        for (auto& M : Decl.Methods) {
            if (M.Name == "this") Fail(M.At, "reserved member name");
            if (T.Fields.contains(M.Name)) Fail(M.At, "method conflicts with field");
            auto Base = T.Methods.find(M.Name);
            auto Inherited = Decl.Parent.empty() ? nullptr : &Program.Classes[Types.at(BaseName(Decl.Parent)).Index];
            if (Base != T.Methods.end() && Inherited) {
                auto Level = Inherited->Access.contains(M.Name) ? Inherited->Access.at(M.Name).Level : Visibility::Public;
                auto Own = Decl.Access.contains(M.Name) ? Decl.Access.at(M.Name).Level : Visibility::Public;
                if (Level == Visibility::Private) Base = T.Methods.end();
                else if (Own > Level) Fail(M.At, "override narrows visibility");
                if (Own == Visibility::Public) Layout.Access.erase(M.Name);
            }
            if (M.Override != (Base != T.Methods.end())) Fail(M.At, "invalid or missing override");
            if (Base != T.Methods.end()) {
                const auto& Contract = *Base->second.Ast;
                if (M.ReturnType.empty()) M.ReturnType = Contract.ReturnType;
                Overrides.emplace_back(Base->second, &M);
            }
            if (Base != T.Methods.end() && (Base->second.Ast->Static || (!Base->second.Ast->ReturnType.empty() && !SameSignature(*Base->second.Ast, M))))
                Fail(M.At, "override signature mismatch");
            if (std::find(M.Parameters.begin(), M.Parameters.end(), "this") != M.Parameters.end())
                Fail(M.At, "this is reserved for the receiver");
            Method Info{&M, Decl.Interface || Decl.NativeModule || !Decl.Alias.empty() ? UINT32_MAX : Prototype(), Decl.At.Text};
            if (Decl.Alias.empty()) Layout.DeclaredMethods.push_back({M.Name, M.Override});
            if (Decl.NativeModule || !Decl.Alias.empty()) {
                T.Methods.insert_or_assign(M.Name, Info);
                continue;
            }
            T.Methods.insert_or_assign(M.Name, Info);
            if (M.Name == "#ctor") Layout.Constructor = Info.Body;
            else if (M.Static) Layout.StaticMethods[M.Name] = Info.Body;
            else {
                if (!Decl.Interface) Layout.Methods[M.Name] = Info.Body;
            }
        }
        std::unordered_set<std::string> Implemented;
        for (const auto& Name : Decl.Interfaces) {
            if (!Implemented.insert(Name).second) Fail(Decl.At, "duplicate interface " + Name);
            auto It = Types.find(BaseName(Name));
            if (It == Types.end() || !It->second.Ast->Interface) Fail(Decl.At, "expected interface");
            Build(It->second);
            for (const auto& [Key, Contract] : View(Name).Methods) {
                auto Actual = T.Methods.find(Key);
                if (Actual != T.Methods.end() && Actual->second.Ast->ReturnType.empty() && Actual->second.Owner == Decl.At.Text)
                    Actual->second.Ast->ReturnType = Contract.Ast->ReturnType;
                if (Actual == T.Methods.end() || Actual->second.Ast->Static || Layout.Access.contains(Key) ||
                    !SameSignature(*Contract.Ast, *Actual->second.Ast)) Fail(Decl.At, "missing interface method " + Key);
            }
            T.Supertypes.push_back(Name);
            Layout.Supertypes.push_back(BaseName(Name));
        }
        T.State = Type::Ready;
        CurrentClass = Enclosing;
    }
    void DeclareBuiltin(std::string Owner, std::string Name, std::vector<std::string> Params,
                          std::string Result, bool OptionalRadix = false) {
        auto& F = ImportedFunctions[Owner + "." + Name];
        F.NativeParameters = true;
        for (const auto& P : Params) {
            auto Arg = std::to_string(F.Parameters.size());
            F.Parameters.push_back(Arg);
            if (P.starts_with("byref ")) F.ReferenceParameters.insert(Arg);
            F.ParameterTypes.push_back(P.starts_with("byref ") ? P.substr(6) : P);
        }
        F.Defaults.resize(F.Parameters.size());
        if (OptionalRadix) F.Defaults.back() = Value::Number(10);
        F.ReturnType = std::move(Result);
    }
    void DeclareReflectionMembers() {
        std::string Descriptor = "descriptor:Descriptor";
        for (auto Key : {"Name","Kind"}) ImportedValues[Descriptor + "." + Key] = "string";
        for (auto Key : {"IsClass","IsInterface","IsEnum","IsNative","IsPrimitive"})
            ImportedValues[Descriptor + "." + Key] = "bool";
        ImportedValues[Descriptor + ".Base"] = Descriptor;
        DeclareBuiltin(Descriptor, "IsAssignableTo", {"dynamic"}, "bool");
        DeclareBuiltin(Descriptor, "GetInterfaces", {}, "Array<descriptor:Descriptor>");
        DeclareBuiltin(Descriptor, "GetFields", {}, "Array<reflection:Field>");
        DeclareBuiltin(Descriptor, "GetMethods", {}, "Array<reflection:Method>");
        DeclareBuiltin(Descriptor, "GetStaticMethods", {}, "Array<reflection:Method>");
        DeclareBuiltin(Descriptor, "GetEnumEntries", {}, "Array<reflection:EnumEntry>");
        DeclareBuiltin(Descriptor, "GetField", {"string"}, "reflection:Field");
        DeclareBuiltin(Descriptor, "GetMethod", {"string"}, "reflection:Method");
        // A missing enum entry returns null. CreateInstance and Invoke depend on the reflected target.
        DeclareBuiltin(Descriptor, "GetEnumValue", {"string"}, "dynamic");
        DeclareBuiltin(Descriptor, "GetEnumName", {"number"}, "dynamic");
        DeclareBuiltin(Descriptor, "CreateInstance", {}, "dynamic");
        for (auto Owner : {"reflection:Field", "reflection:Method", "reflection:EnumEntry"})
            ImportedValues[std::string(Owner) + ".Name"] = "string";
        ImportedValues["reflection:Field.TypeName"] = "string";
        ImportedValues["reflection:Field.Type"] = Descriptor;
        ImportedValues["reflection:Method.IsStatic"] = "bool";
        ImportedValues["reflection:Method.ParameterCount"] = "number";
        ImportedValues["reflection:Method.ReturnTypeName"] = "string";
        ImportedValues["reflection:Method.ParameterTypeNames"] = "Array<string>";
        ImportedValues["reflection:EnumEntry.Value"] = "number";
        DeclareBuiltin("reflection:Field", "Get", {"dynamic"}, "dynamic");
        DeclareBuiltin("reflection:Field", "Set", {"dynamic","dynamic"}, "dynamic");
        DeclareBuiltin("reflection:Method", "Invoke", {"dynamic","Array"}, "dynamic");
        DeclareBuiltin("descriptor:number", "Parse", {"string"}, "number");
        DeclareBuiltin("descriptor:number", "ParseInt", {"string","number"}, "number", true);
        DeclareBuiltin("descriptor:byte", "Parse", {"string","number"}, "byte", true);
        DeclareBuiltin("descriptor:bool", "Parse", {"string"}, "bool");
        DeclareBuiltin("descriptor:number", "TryParse", {"string","byref number"}, "bool");
        DeclareBuiltin("descriptor:number", "TryParseInt", {"string","byref number","number"}, "bool", true);
        DeclareBuiltin("descriptor:byte", "TryParse", {"string","byref byte","number"}, "bool", true);
        DeclareBuiltin("descriptor:bool", "TryParse", {"string","byref bool"}, "bool");
        DeclareBuiltin("descriptor:string", "Join", {"Array<string>","string"}, "string");
        DeclareBuiltin("descriptor:string", "FromCodePoint", {"number"}, "string");
        DeclareBuiltin("descriptor:string", "IsEmpty", {"string"}, "bool");
    }
    bool Assignable(const std::string& Expected, const std::string& Actual) const {
#ifdef FEATHER_ENABLE_FFI
        if (Expected == "pointer" && Foreign::IsCallback(Actual)) return true;
        if (Foreign::IsCallback(Expected) && Actual.starts_with("(")) return SameType(Foreign::CallbackScript(Expected), Actual);
#endif
        if (Actual.starts_with("(") && Expected.starts_with("(") && Actual.find('?') != Actual.npos) {
            auto Source = FunctionType::Parse(Actual);
            auto Target = FunctionType::Parse(Expected);
            if (Target.Parameters.size() <= Source.Parameters.size()) {
                for (size_t I = 0; I < Source.Parameters.size(); ++I) {
                    if (Source.Parameters[I].ends_with('?')) Source.Parameters[I].pop_back();
                    else if (I >= Target.Parameters.size()) return false;
                }
                Source.Parameters.resize(Target.Parameters.size());
                if (SameType(Expected, Source.Text())) return true;
            }
        }
        if (Expected == "descriptor:Descriptor" && Actual.starts_with("descriptor:")) return true;
        if ((Expected == "pointer" || Expected == "ByteBuffer" || Expected == "object" ||
             Expected == "Array" || Expected.starts_with("Array<") ||
             Expected == "Function" || Expected.starts_with("(")) && Actual == "null") return true;
        if (Expected != Actual && Expected == BaseName(Actual) && !TypeParametersOf(Program, Expected).empty()) return true;
        if ((Actual == "null" && Types.contains(BaseName(Expected))) || SameType(Expected, Actual) || Expected == "dynamic") return true;
        auto It = Types.find(BaseName(Actual));
        if (It == Types.end()) return false;
        const auto& C = *It->second.Ast;
        auto Args = Arguments(Actual);
        return std::ranges::any_of(It->second.Supertypes, [&](const auto& P) {
            return SameType(Expected, Substitute(P, C.TypeParameters, Args));
        });
    }
    void Check(const Token& At, const std::string& Expected, const std::string& Actual) {
        if (Expected.empty() || Actual.empty()) Fail(At, "type annotation required");
        if (Expected != "dynamic" && Actual == "dynamic")
            Fail(At, "expected " + Expected + ", use an explicit as " + Expected + " cast");
        if (!Assignable(Expected, Actual)) Fail(At, "expected " + Expected + ", got " + Actual);
    }
    std::optional<std::string> Lookup(const Token& At, const std::string& Name) {
        for (auto S = Scopes.rbegin(); S != Scopes.rend(); ++S)
            if (auto It = S->find(Name); It != S->end()) return It->second;
        if (auto It = Globals.find(Name); It != Globals.end()) {
            if (It->second.empty()) Fail(At,
                "cannot infer type of forward global " + Name + "; specify its type");
            return It->second;
        }
        if (Enums.contains(Name)) return "#" + Name;
        if (Types.contains(Name)) return "#" + Name;
        if (auto It = Functions.find(Name); It != Functions.end()) {
            auto& Function = *It->second;
            if (Function.ReturnType.empty()) AnalyzeNamed(Function);
            return Signature(Function);
        }
        return {};
    }
    static std::string Signature(const FunctionAst& F) {
        if (F.ReturnType.empty()) Fail(F.At, "cannot infer return type for " + F.Name + "; specify a result type");
        if (!F.RestType.empty()) return "Function";
        FunctionType Type;
        for (std::size_t I = 0; I < F.Parameters.size(); ++I) {
            const auto& P = F.ParameterTypes[I];
            if (P.empty()) Fail(F.At, "parameter " + F.Parameters[I] + " requires a type");
            bool Ref = F.ReferenceParameters.contains(F.Parameters[I]) ||
                (I < F.AbiParameters.size() && F.AbiParameters[I].starts_with("byref "));
            Type.Parameters.push_back((Ref ? "byref " + P : P) + (!F.Captures.empty() && F.Defaults[I] ? "?" : ""));
        }
        Type.Result = F.ReturnType;
        return Type.Text();
    }
    std::string CallSignature(Node& Call, const std::string& Name) {
        auto Type = FunctionType::Parse(Name);
        FunctionAst F;
        for (const auto& P : Type.Parameters) {
            auto Arg = std::to_string(F.Parameters.size());
            F.Parameters.push_back(Arg);
            if (P.starts_with("byref ")) F.ReferenceParameters.insert(Arg);
            bool Optional = P.ends_with('?');
            F.ParameterTypes.push_back(Optional ? P.substr(0, P.size() - 1) : P.starts_with("byref ") ? P.substr(6) : P);
            F.Defaults.push_back(Optional ? std::optional(Value{}) : std::nullopt);
        }
        CheckArgs(Call, F);
        // A zero-argument callable may be an erased bound Array<T>.Pop.
        return Read(Call, Type.Result, Type.Parameters.empty());
    }
    void ValidateType(const Token& At, const std::string& Name, bool AllowVoid = false) {
        Retain(Name);
        if (!Name.starts_with("(") && (!CurrentClass || CurrentClass->Alias.empty())) CheckNested(At, BaseName(Name));
        if (std::ranges::find(Parameters, Name) != Parameters.end()) return;
        if (!Name.starts_with("(") && Name.find('<') != Name.npos) {
            auto Base = BaseName(Name);
            auto Count = TypeParametersOf(Program, Base).size();
            auto Args = Arguments(Name);
            if (!Count || Args.size() != Count) Fail(At, "wrong type argument count for " + Base);
            for (const auto& A : Args) ValidateType(At, A);
            return;
        }
        if (Name.starts_with("(")) {
            auto Type = FunctionType::Parse(Name);
            if (Type.Result.empty()) Fail(At, "invalid function type");
            for (const auto& P : Type.Parameters)
                ValidateType(At, P.ends_with('?') ? P.substr(0, P.size() - 1) : P.starts_with("byref ") ? P.substr(6) : P);
            ValidateType(At, Type.Result, true);
            return;
        }
#ifdef FEATHER_ENABLE_FFI
        if (Foreign::IsCallback(Name) || Name == "pointer") return;
#endif
        if (Name == "dynamic" || Name == "object" || Name == "number" || Name == "byte" ||
            Enums.contains(Name) || Name == "Function" || Name == "null" || Name == "Error" || Name == "Array" || Name == "string" || Name == "ByteBuffer" || Name == "bool" || Types.contains(Name) || (AllowVoid && Name == "void")) return;
        Fail(At, "unknown type " + Name);
    }
    void CheckArgs(Node& Call, const FunctionAst& Method, std::size_t First = 1) {
        auto N = Call.Children.size() - First;
        if ((N > Method.Parameters.size() && Method.RestType.empty()) || (N < Method.Parameters.size() && !Method.Defaults[N]))
            Fail(Call.At, "wrong argument count");
        std::unordered_map<std::string, std::string> RefTypes;
        for (std::size_t I = 0; I < N; ++I) {
            auto& Arg = *Call.Children[I + First];
            const auto Abi = I < Method.AbiParameters.size() ? Method.AbiParameters[I] : std::string{};
            bool Ref = I < Method.Parameters.size() && Method.ReferenceParameters.contains(Method.Parameters[I]);
            if ((Ref || Abi.starts_with("byref ")) != Arg.ByRef) Fail(Arg.At, "byref argument modifier mismatch");
            if (Arg.ByRef) {
                auto [It, New] = RefTypes.emplace(Arg.Name, Abi);
                if (!New && It->second != Abi) Fail(Arg.At, "conflicting byref types for the same local");
                auto Binding = Lookup(Arg.At, Arg.Name);
                if (!Binding || !SameType(Method.ParameterTypes[I], *Binding))
                    Fail(Arg.At, "byref requires a variable of type " + Method.ParameterTypes[I]);
                Arg.CheckedRef = true;
                const auto& Type = Method.ParameterTypes[I];
                Arg.RefContract = Contract(Type);
            }
            auto& Expected = I < Method.Parameters.size() ? Method.ParameterTypes[I] : Method.RestType;
            if (!Arg.ByRef && !Method.NativeParameters) {
                auto Type = EraseType(Expected, Parameters);
                if (std::ranges::find(Parameters, Expected) != Parameters.end())
                    Arg.CallContract = Contract(Expected);
                else if (Type == "number" || Type == "byte" || Type == "string" || Type == "bool" || Types.contains(Type))
                    Arg.CallContract = Contract(Type);
            }
            auto Actual = AnalyzeAs(Arg, Expected);
            bool WidensByte = Method.NativeParameters && !Arg.ByRef && Expected == "number" && Actual == "byte";
            bool RawGeneric = Method.NativeParameters && !Arg.ByRef && Actual.find('<') != Actual.npos && Expected == BaseName(Actual);
            bool NullDefault = Method.NativeParameters && Actual == "null" && I < Method.Defaults.size() &&
                Method.Defaults[I] && Method.Defaults[I]->GetType() == ValueType::Null;
            if (!NullDefault && !WidensByte && !RawGeneric && !(Actual == "null" && (Abi == "utf8z" || Abi == "utf16z")))
                Check(Arg.At, Expected, Actual);
#ifdef FEATHER_ENABLE_FFI
            if (Abi != "intptr" && (Abi.starts_with("int") || Abi.starts_with("uint"))) {
                bool Negative = Arg.Kind == NodeKind::Unary && Arg.At.Kind == TokenKind::Minus;
                const auto& Literal = Negative ? *Arg.Children.front() : Arg;
                if (Literal.Kind == NodeKind::Literal && Literal.Literal.IsNumeric()) {
                    double V = Literal.Literal.AsNumber() * (Negative ? -1 : 1);
                    bool Signed = Abi.starts_with("int");
                    int Bits = std::stoi(Abi.substr(Signed ? 3 : 4));
                    double Limit = static_cast<double>(std::uint64_t{1} << (Bits - Signed));
                    if (std::trunc(V) != V || V < (Signed ? -Limit : 0) || V >= Limit)
                        Fail(Arg.At, "integer outside " + Abi + " range");
                }
            }
#endif
        }
    }
    std::string CallResult(Node& N, const std::string& Target) {
        if (Types.contains(BaseName(Target))) {
            auto& T = View(Target);
            auto Method = T.Methods.find("meta:call");
            if (Method == T.Methods.end()) Fail(N.At, "class has no meta:call");
            CheckMember(N.At, T, "meta:call");
            ResolveMethodResult(Method->second);
            CheckArgs(N, *Method->second.Ast);
            return Read(N, Method->second.Ast->ReturnType, T.Erased);
        }
        if (Target.starts_with("(")) return CallSignature(N, Target);
        Fail(N.At, "value is not callable; cast to a function signature or use vm.Invoke");
    }
    struct SelectResult {
        std::string Expected;
        std::optional<std::string> Type;
    };
    std::unordered_map<const Node*, SelectResult> SelectResults;

    std::string AnalyzeAs(Node& N, const std::string& Expected) {
        if (N.Kind == NodeKind::ArrayLiteral || N.Kind == NodeKind::Call) N.Type = Expected;
        if (N.Kind == NodeKind::SelectValue) SelectResults[&N].Expected = Expected;
        if (N.Kind == NodeKind::AnonymousFunction && Expected.starts_with("(")) {
            auto Contract = FunctionType::Parse(Expected);
            auto& F = *N.Function;
            auto Count = Contract.Parameters.size();
            if (Count != F.Parameters.size() &&
                (F.Captures.empty() || Count > F.Parameters.size() || !F.Defaults[Count]))
                Fail(N.At, "callback parameter count mismatch");
            for (std::size_t I = 0; I < Count; ++I) {
                const auto& P = Contract.Parameters[I];
                if (P.starts_with("byref ") != F.ReferenceParameters.contains(F.Parameters[I]))
                    Fail(N.At, "callback byref parameter mismatch");
                if (F.ParameterTypes[I].empty()) F.ParameterTypes[I] = P.starts_with("byref ") ? P.substr(6) : P;
            }
            if (F.ReturnType.empty()) F.ReturnType = Contract.Result;
        }
        return Analyze(N);
    }
    TypeId Contract(const std::string& Name) {
        Retain(Name);
        return Program.AddType(Name, CurrentClass ? CurrentClass->At.Text : "");
    }
    std::string ApplyArguments(const Node& N, std::string Target) {
        if (N.TypeArguments.empty()) return Target;
        if (!Target.starts_with("#")) Fail(N.At, "type arguments require a class name");
        ValidateType(N.At, Target.substr(1) + N.TypeArguments);
        return Target + N.TypeArguments;
    }
    std::optional<TypeId> MethodApplication(const Method& M, const std::string& Receiver) {
        auto& Owner = *Types.at(M.Owner).Ast;
        if (Owner.TypeParameters.empty() || !Owner.Alias.empty() || Owner.Interface || Owner.NativeModule ||
            !M.Ast->ReferenceParameters.empty()) return {};
        if (BaseName(Receiver) == M.Owner)
            return Receiver.find('<') == Receiver.npos ? std::nullopt : std::optional(Contract(Receiver));
        for (const auto& Parent : View(Receiver).Supertypes)
            if (BaseName(Parent) == M.Owner && Parent.find('<') != Parent.npos) return Contract(Parent);
        return {};
    }
    std::string ClassExpression(Node& N, const std::string& Applied, bool Call) {
        Retain(Applied.substr(1));
        CheckNested(N.At, BaseName(Applied.substr(1)));
        if (!Call) return Applied;
        auto Instance = Applied.substr(1);
        auto Name = BaseName(Instance);
        if (Enums.contains(Name)) Fail(N.At, "enum is not callable");
        auto& T = Types.at(Name);
        if (T.Ast->NativeModule) {
            if (T.Ast->DefinitionName.find('.') == Name.npos) Fail(N.At, "invalid constructor call");
            const auto& Methods = View(Instance).Methods;
            auto Ctor = Methods.find("New");
            if (Ctor == Methods.end() || !Ctor->second.Ast->Static || !SameType(Ctor->second.Ast->ReturnType, Instance))
                Fail(N.At, "native class has no constructor");
            CheckMember(N.At, T, "New");
            CheckArgs(N, *Ctor->second.Ast);
            if (Instance.find('<') != Instance.npos) N.Children.front()->FactoryType = Contract(Instance);
        } else {
            if (T.Ast->Interface) Fail(N.At, "invalid constructor call");
            auto& V = View(Instance);
            if (auto C = V.Methods.find("#ctor"); C != V.Methods.end()) {
                CheckMember(N.At, V, "#ctor");
                CheckArgs(N, *C->second.Ast);
                N.Children[0] = Make(NodeKind::FunctionRef, N.At);
                N.Children[0]->Index = C->second.Body;
                N.ReceiverApplication = MethodApplication(C->second, Instance);
            } else {
                if (N.Children.size() != 1) Fail(N.At, "invalid constructor call");
                N.Children.clear();
            }
            N.Kind = NodeKind::Construct;
            N.Index = T.Index;
            if (Instance.find('<') != Instance.npos) N.AppliedType = Contract(Instance);
        }
        return Instance;
    }
    void ResolveLexicalName(Node& N) const {
        if (!N.Type.empty() && N.Type != N.Name &&
            !std::ranges::any_of(Scopes, [&](const auto& Scope) { return Scope.contains(N.Name); }))
            N.Name = N.Type;
    }
    std::string Analyze(Node& N, bool Writing = false, std::optional<std::string>* GetterType = nullptr) {
        DepthGuard Guard(Depth, N.At);
        if (N.Kind == NodeKind::ArrayLiteral) {
            const bool Typed = N.Type.starts_with("Array<");
            const auto Expected = Typed ? Arguments(N.Type).front() : std::string{};
            std::optional<std::string> Common;
            for (auto& Item : N.Children) {
                auto Actual = AnalyzeAs(*Item, Expected);
                if (Typed) Check(Item->At, Expected, Actual);
                if (!Common) Common = Actual;
                else if (!SameType(*Common, Actual)) Common = "dynamic";
            }
            if (Typed) N.AppliedType = Contract(N.Type);
            if (Typed) return N.Type;
            if (!Common || *Common == "dynamic" || *Common == "null" || *Common == "void")
            { N.AppliedType = Contract("Array<dynamic>"); return "Array"; }
            auto Result = "Array<" + *Common + ">";
            N.AppliedType = Contract(Result);
            return Result;
        }
        if (N.Kind == NodeKind::Literal) return N.Type.empty() ? LiteralType(N.Literal) : N.Type;
        if (N.Kind == NodeKind::Name) {
            ResolveLexicalName(N);
            if ((Writing || N.ByRef) && Globals.contains(N.Name) && Globals.at(N.Name).starts_with("module:") &&
                !std::ranges::any_of(Scopes, [&](const auto& S) { return S.contains(N.Name); }))
                Fail(N.At, "cannot assign to import " + N.Name);
            if ((Writing || N.ByRef) && Functions.contains(N.Name) &&
                !std::ranges::any_of(Scopes, [&](const auto& S) { return S.contains(N.Name); }))
                Fail(N.At, "cannot assign to top-level def " + N.Name);
            if ((Writing || N.ByRef) && CurrentFunction && !CurrentFunction->Captures.empty() &&
                Scopes.front().contains(N.Name) &&
                std::none_of(Scopes.begin() + 1, Scopes.end(), [&](const auto& S) { return S.contains(N.Name); }))
                Fail(N.At, "captured variable is read-only: " + N.Name);
            if (N.Name == "this" && !Lookup(N.At, "this")) Fail(N.At, "this requires an instance method");
            if (TypeAliases.contains(N.Name) && !std::any_of(Scopes.begin(), Scopes.end(), [&](const auto& S) { return S.contains(N.Name); }))
                Fail(N.At, "type alias used as a value: " + N.Name);
            if (auto Binding = Lookup(N.At, N.Name)) {
                auto Type = ApplyArguments(N, *Binding);
                if (Type.starts_with("#")) CheckNested(N.At, BaseName(Type.substr(1)));
                return Type;
            }
            if (N.Name == "array") return "()->Array";
            if (N.Name == "ByteBuffer") return "(number)->ByteBuffer";
            if (N.Name == "Error") return "(string)->Error";
            if (N.Name == "__quick_operator_hash" || N.Name == "__quick_operator_dollar" ||
                N.Name == "__quick_operator_ampersand" || N.Name == "__quick_operator_right_angle_bucket")
                return "(string)->void";
            Fail(N.At, "undeclared name: " + N.Name);
        }
        if (N.Kind == NodeKind::Cast) {
            if (N.Type == "dynamic") Fail(N.At, "as requires a concrete type or interface");
            ValidateType(N.At, N.Type);
            auto Source = Analyze(*N.Children[0]);
#ifdef FEATHER_ENABLE_FFI
            if (N.At.Kind != TokenKind::Is && Foreign::IsCallback(N.Type) && Source != "dynamic") Check(N.At, N.Type, Source);
#endif
            auto StaticType = N.Type;
            N.AppliedType = Contract(StaticType);
            return N.At.Kind == TokenKind::Is ? "bool" : StaticType;
        }
        if (N.Kind == NodeKind::Var) {
            if (N.Name == "this" || N.Name == "dynamic" || Enums.contains(N.Name) || Types.contains(N.Name)) Fail(N.At, "reserved variable name");
            if (!N.Type.empty()) ValidateType(N.At, N.Type);
            std::string Actual;
            if (!N.Children.empty()) Actual = N.Children[0]->Kind == NodeKind::Import ? "module:" + N.Name : AnalyzeAs(*N.Children[0], N.Type);
            if (N.Type.empty() && (N.Children.empty() || Actual == "null" || Actual == "dynamic" || Actual == "void"))
                Fail(N.At, "cannot infer variable type for " + N.Name);
            if (!N.Type.empty() && N.Children.empty() && N.Type != "dynamic" && !Types.contains(BaseName(N.Type))) {
                auto Init = Make(NodeKind::Literal, N.At);
                if (Enums.contains(N.Type)) Init->Literal = Value::Number(Enums.at(N.Type)->Entries.front().Value);
                else if (N.Type == "bool") Init->Literal = Value::Bool(false);
                else if (N.Type == "number") Init->Literal = Value::Number(0);
                else if (N.Type == "byte") Init->Literal = Value::Byte(0);
                else if (N.Type == "string") Init->Literal = Value::String("");
                else if (!Assignable(N.Type, "null")) Fail(N.At, "initializer required for " + N.Type);
                Actual = N.Type;
                N.Children.push_back(std::move(Init));
            }
            if (!N.Children.empty() && !N.Type.empty()) Check(N.At, N.Type, Actual);
            if (!N.Children.empty() && !N.Type.empty() && N.Type != "dynamic" &&
                N.Type.starts_with("callback(") && N.Type != Actual)
                N.Children[0]->CallbackType = N.Type;
            (Scopes.empty() ? Globals : Scopes.back())[N.Name] = N.Type.empty() ? Actual : N.Type;
            return "void";
        }
        if (N.Kind == NodeKind::Try) {
            Analyze(*N.Children[0]);
            if (!N.Name.empty()) {
                Scopes.emplace_back();
                Scopes.back()[N.Name] = "Error";
                for (auto& Statement : N.Children[1]->Children) Analyze(*Statement);
                Scopes.pop_back();
            }
            if (N.HasFinally) Analyze(*N.Children.back());
            return "void";
        }
        if (N.Kind == NodeKind::Throw) {
            Check(N.At, "Error", Analyze(*N.Children[0]));
            return "void";
        }
        if (N.Kind == NodeKind::Block) {
            Scopes.emplace_back();
            for (auto& S : N.Children) Analyze(*S);
            Scopes.pop_back();
            return "void";
        }
        if (N.Kind == NodeKind::Return) {
            if (CurrentFunction && CurrentFunction->Name == "#ctor" && !N.Children.empty())
                Fail(N.At, "constructor cannot return a value");
            auto Actual = N.Children.empty() ? std::string("void") : AnalyzeAs(*N.Children[0], ReturnType);
            if (!ReturnType.empty()) Check(N.At, ReturnType, Actual);
            if (!N.Children.empty() && ReturnType.starts_with("("))
                N.Children.front()->ReadContract = Contract(ReturnType);
            if (ReturnType.starts_with("callback(") && Actual != ReturnType)
                N.Children[0]->CallbackType = ReturnType;
            if (Inferred) {
                if (Actual == "dynamic" || Actual == "null") Inferred->Ambiguous = true;
                else if (!Inferred->Type) Inferred->Type = Actual;
                else if (!SameType(*Inferred->Type, Actual)) Inferred->Ambiguous = true;
            }
            return "void";
        }
        if (N.Kind == NodeKind::Out) {
            if (!N.Children.empty()) {
                auto& Result = SelectResults.at(N.Target);
                auto Actual = AnalyzeAs(*N.Children[0], Result.Expected);
                if (!Result.Expected.empty()) Check(N.At, Result.Expected, Actual);
                if (Result.Expected.starts_with("callback(") && Actual != Result.Expected)
                    N.Children[0]->CallbackType = Result.Expected;
                if (FallsThrough(*N.Children[0])) {
                    if (!Result.Type) Result.Type = Actual;
                    else if (!SameType(*Result.Type, Actual)) {
                        if (Result.Expected.empty()) Fail(N.At, "cannot infer select result; specify a type");
                        Result.Type = Result.Expected;
                    }
                }
            }
            return "void";
        }
        if (N.Kind == NodeKind::Select || N.Kind == NodeKind::SelectValue) {
            auto& Result = SelectResults[&N];
            auto Subject = Analyze(*N.Children[0]);
            auto Supported = [&](const std::string& T) {
                return T == "dynamic" || T == "number" || T == "byte" || T == "bool" ||
                    T == "string" || T == "null" || Enums.contains(T);
            };
            if (!Supported(Subject)) Fail(N.At, "invalid select operand");
            std::unordered_set<std::int32_t> Covered;
            for (size_t I = 1; I < N.Children.size(); ++I) {
                auto& Arm = *N.Children[I];
                for (size_t J = 0; J + 1 < Arm.Children.size(); ++J) {
                    auto& Label = *Arm.Children[J];
                    if (Label.Children.empty()) continue;
                    auto& Expr = *Label.Children[0];
                    auto Key = Analyze(Expr);
                    if (!Supported(Key)) Fail(Label.At, "invalid case operand");
                    if (Subject != "dynamic" && !SameType(Subject, Key) &&
                        !((Subject == "number" || Subject == "byte") && (Key == "number" || Key == "byte")))
                        Fail(Label.At, "case requires " + Subject);
                    if (Enums.contains(Subject) && Expr.Kind == NodeKind::Literal)
                        Covered.insert(static_cast<std::int32_t>(Expr.Literal.AsNumber()));
                }
                auto& Block = *Arm.Children.back();
                Analyze(Block);
                if (N.Kind == NodeKind::SelectValue && FallsThrough(Block))
                    Fail(Arm.At, "select branch may end without out");
            }
            if (Enums.contains(Subject) && std::ranges::all_of(Enums.at(Subject)->Entries,
                [&](const EnumEntry& E) { return Covered.contains(E.Value); })) N.Exhaustive = true;
            if (N.Kind == NodeKind::SelectValue && !N.Exhaustive)
                Fail(N.At, "expression select requires default or exhaustive enum cases");
            if (N.Kind == NodeKind::SelectValue && !Result.Type && Result.Expected.empty())
                Fail(N.At, "cannot infer select result; specify a type");
            auto Type = Result.Type.value_or(N.Kind == NodeKind::Select ? "void" : Result.Expected);
            SelectResults.erase(&N);
            return Type;
        }
        if (N.Kind == NodeKind::Assign) {
            auto& Left = *N.Children[0];
            const bool Compound = N.Operator != TokenKind::Assign;
            std::optional<std::string> Getter;
            auto Target = Analyze(Left, true, Compound ? &Getter : nullptr);
            if ((Left.Kind != NodeKind::Name && Left.Kind != NodeKind::Member) || Left.Name == "this" || Target.starts_with("#") || Target.starts_with("module:"))
                Fail(Left.At, "invalid assignment target");
            auto Value = Compound ? OperatorResult(N, Getter.value_or(Target), Analyze(*N.Children[1]))
                                  : AnalyzeAs(*N.Children[1], Target);
            Check(N.At, Target, Value);
            if (Target.starts_with("callback(") && Value != Target)
                N.Children[1]->CallbackType = Target;
            return Value;
        }
        bool Call = N.Kind == NodeKind::Call;
        if (Call) {
            auto& Target = *N.Children[0];
            bool Init = Target.Kind == NodeKind::Name && Target.Name == "super";
            bool BaseMethod = Target.Kind == NodeKind::Member && Target.At.Kind == TokenKind::Dot &&
                Target.Children[0]->Kind == NodeKind::Name && Target.Children[0]->Name == "super";
            if (Init || BaseMethod) {
                if (!CurrentClass || CurrentClass->Parent.empty() || !CurrentFunction || CurrentFunction->Static || !Lookup(N.At, "this"))
                    Fail(N.At, "super requires a derived instance method");
                if (BaseMethod && !Target.TypeArguments.empty()) Fail(N.At, "methods cannot take type arguments");
                if (Init && &N != BaseInitializer) Fail(N.At, "super must be the first constructor statement");
                auto& Base = View(CurrentClass->Parent);
                auto Name = Init ? std::string("#ctor") : Target.Children[1]->Literal.AsString();
                auto M = Base.Methods.find(Name);
                if (M == Base.Methods.end()) {
                    if (!Init || N.Children.size() != 1) Fail(N.At, "invalid base call");
                    N.Kind = NodeKind::Literal; N.Children.clear();
                    return "void";
                }
                if (M->second.Ast->Static) Fail(N.At, "super requires an instance method");
                CheckMember(N.At, Base, Name);
                ResolveMethodResult(M->second);
                CheckArgs(N, *M->second.Ast);
                auto Self = Make(NodeKind::Name, N.At); Self->Name = "this";
                Self->CallContract = Contract(BaseName(CurrentClass->Parent));
                N.Children[0] = Make(NodeKind::FunctionRef, N.At);
                N.Children[0]->Index = M->second.Body;
                N.ReceiverApplication = MethodApplication(M->second, CurrentClass->Parent);
                N.Children.insert(N.Children.begin() + 1, std::move(Self));
                return Read(N, M->second.Ast->ReturnType, Base.Erased);
            }
        }
        if (Call && N.Children[0]->Kind == NodeKind::Name) {
            ResolveLexicalName(*N.Children[0]);
            auto& Name = N.Children[0]->Name;
            if (auto Binding = Lookup(N.At, Name)) {
                auto Target = ApplyArguments(*N.Children[0], *Binding);
                if (Target.starts_with("#")) return ClassExpression(N, Target, true);
                if (Target == "dynamic" || Target.starts_with("&")) Fail(N.At, "explicit cast or Invoke required");
            }
            bool Shadowed = Globals.contains(Name) || std::any_of(Scopes.begin(), Scopes.end(), [&](const auto& S){ return S.contains(Name); });
            if (!Shadowed && !Functions.contains(Name) && Name == "array" && N.Children.size() == 1) {
                N.Kind = NodeKind::ArrayLiteral;
                N.Children.clear();
                return Analyze(N);
            }
            if (!Shadowed && !Functions.contains(Name) && Name == "Error") {
                if (N.Children.size() != 2 || N.Children[1]->ByRef) Fail(N.At, "Error expects one message");
                Check(N.At, "string", Analyze(*N.Children[1]));
                N.Kind = NodeKind::MakeError;
                return "Error";
            }
            if (!Shadowed && !Functions.contains(Name) && Name == "ByteBuffer") {
                if (N.Children.size() != 2 || N.Children[1]->ByRef) Fail(N.At, "ByteBuffer expects one byte count");
                auto Size = Analyze(*N.Children[1]);
                if (Size != "byte") Check(N.At, "number", Size);
                return "ByteBuffer";
            }
            if (!Shadowed && Functions.contains(Name)) N.DirectTarget = Program.Bindings.at(Name).Target;
            if (auto F = Functions.find(Name); !Shadowed && F != Functions.end()) {
                CheckArgs(N, *F->second);
                return F->second->ReturnType;
            }
        }
        Node* Member = Call ? N.Children[0].get() : &N;
        if (Member->Kind == NodeKind::Member) {
            auto Owner = Analyze(*Member->Children[0]);
            bool Reflection = Owner.starts_with("descriptor:") || Owner.starts_with("reflection:");
            const bool GcClass = Owner == "builtin:vm.GC";
            if (Owner.starts_with("module:") || Reflection || GcClass) {
                auto& Key = *Member->Children[1];
                if (Key.Kind == NodeKind::Literal && Key.Literal.GetType() == ValueType::String) {
                    auto Qualified = (Reflection || GcClass ? Owner : Owner.substr(7)) + "." + Key.Literal.AsString();
                    if (Reflection) {
                        if (!ImportedValues.contains("descriptor:Descriptor.Name")) DeclareReflectionMembers();
                        if (Owner.starts_with("descriptor:") && !ImportedFunctions.contains(Qualified) && !ImportedValues.contains(Qualified))
                            Qualified = "descriptor:Descriptor." + Key.Literal.AsString();
                    }
                    if (!Member->TypeArguments.empty() && !PublicTypes.contains(Qualified))
                        Fail(Key.At, "type arguments require a class name");
                    if (auto It = ImportRefs.find(Qualified); It != ImportRefs.end()) {
                        auto& Ref = It->second;
                        if (!Ref.Slot) {
                            auto K = Program.AddString(Ref.Name);
                            if (K > UINT16_MAX || Program.ImportedFunctions.size() > UINT16_MAX)
                                Fail(Key.At, "too many import references");
                            Ref.Slot = static_cast<std::uint16_t>(Program.ImportedFunctions.size());
                            const auto& F = ImportedFunctions.at(Qualified);
                            auto Required = F.Parameters.size();
                            while (Required && F.Defaults[Required - 1]) --Required;
                            Program.ImportedFunctions.push_back({Ref.Alias, static_cast<std::uint16_t>(K), Ref.Target,
                                Ref.Fingerprint, DeclarationType(Program, F, {}),
                                F.RestType.empty() ? std::nullopt : std::optional(Program.AddType(F.RestType)),
                                static_cast<std::uint16_t>(Required), Ref.ProvenResult});
                        }
                        Member->ImportRef = Ref.Slot;
                    }
                    if (auto Fn = ImportedFunctions.find(Qualified); Fn != ImportedFunctions.end()) {
                        RetainSignature(Fn->second);
                        if (Writing) Fail(Key.At, "cannot assign to a method");
                        if (!Call) return Signature(Fn->second);
                        const auto& Decl = Fn->second;
                        CheckArgs(N, Fn->second);
                        auto Scalar = [](const std::string& T) { return T == "number" || T == "bool"; };
                        auto Count = static_cast<unsigned>(Decl.ParameterTypes.size());
                        if (Owner.starts_with("module:") && Decl.NativeParameters && Decl.RestType.empty() &&
                            Count <= NativeScalarAbi::MaxArguments && Count + 1 == N.Children.size() &&
                            Scalar(Decl.ReturnType) && std::ranges::all_of(Decl.ParameterTypes, Scalar)) {
                            unsigned Mask = Decl.ReturnType == "bool";
                            for (unsigned J = 0; J < Count; ++J)
                                Mask |= unsigned(Decl.ParameterTypes[J] == "bool") << (J + 1);
                            N.ScalarAbi = NativeScalarAbi::Encode(Count, Mask);
                        }
                        return Read(N, Decl.ReturnType, Member->ImportRef && !Program.ImportedFunctions[*Member->ImportRef].ProvenResult &&
                                    (Scalar(Decl.ReturnType) || Decl.ReturnType == "byte" || Decl.ReturnType == "string"));
                    }
                    if (auto V = ImportedVariables.find(Qualified); V != ImportedVariables.end()) {
                        if (Writing || GetterType) Fail(Key.At, "cannot assign to a module export");
                        Retain(V->second);
                        if (Call) {
                            Read(*Member, V->second, true);
                            return CallResult(N, V->second);
                        }
                        return Read(N, V->second, true);
                    }
                    if (auto V = ImportedValues.find(Qualified); V != ImportedValues.end()) {
                        Retain(V->second);
                        if (Writing || GetterType) Fail(Key.At, "cannot assign to a read-only member");
                        if (Call) Fail(Key.At, "constant is not callable");
                        return V->second;
                    }
                    if (Reflection) Fail(Key.At, "unknown reflection member");
                    if (GcClass) Fail(Key.At, "unknown vm.GC member");
                    if (Types.contains(Canonical(Qualified)) || Enums.contains(Qualified)) {
                        if (!PublicTypes.contains(Qualified) || Key.Literal.AsString().find('.') != std::string::npos)
                            Fail(Key.At, "type is not exported: " + Qualified);
                        return ClassExpression(N, ApplyArguments(*Member, "#" + Canonical(Qualified)), Call);
                    }
                }
            }
            if (Owner.starts_with("#")) {
                auto& Key = *Member->Children[1];
                if (Key.Kind == NodeKind::Literal && Key.Literal.GetType() == ValueType::String) {
                    auto Name = Canonical(Owner.substr(1) + "." + Key.Literal.AsString());
                    if (Key.Literal.AsString().find('.') == Name.npos && (Types.contains(Name) || Enums.contains(Name))) {
                        if (Writing) Fail(Key.At, "cannot assign to a nested type");
                        return ClassExpression(N, ApplyArguments(*Member, "#" + Name), Call);
                    }
                }
            }
            if (!Member->TypeArguments.empty()) Fail(Member->At, "type arguments require a class name");
            if (std::ranges::find(Parameters, Owner) != Parameters.end())
                Fail(Member->At, "cast an unconstrained type parameter before member access");
            auto& MemberKey = *Member->Children[1];
            const auto* ArrayMethod = MemberKey.Kind == NodeKind::Literal && MemberKey.Literal.GetType() == ValueType::String
                ? ArrayMembers::Find(MemberKey.Literal.AsString()) : nullptr;
            if (Owner == "dynamic")
                Fail(Member->At, "cast dynamic with as before member access");
            if (ArrayMethod && !Writing &&
                (Owner == "Array" || Owner.starts_with("Array<"))) {
                auto Args = Arguments(Owner);
                auto Params = TypeParametersOf(Program, "Array");
                auto Resolve = [&](std::string_view Type) {
                    auto Bound = Substitute(std::string(Type), Params, Args);
                    return Args.empty() ? EraseType(Bound, {}) : Bound;
                };
                auto Result = Resolve(ArrayMethod->Result);
                if (!Call) return BuiltinSignature(*ArrayMethod, Resolve);
                if (Member->At.Kind == TokenKind::Dot) {
                    N.ArrayReceiver = Contract(Owner);
                    if (ArrayMethod->Action != ArrayMembers::Operation::Add) {
                        N.Builtin = Op::CallArrayMethod;
                        N.BuiltinMethod = uint16_t(ArrayMethod - ArrayMembers::Methods);
                    }
                }
                auto Count = N.Children.size() - 1;
                if (!ArrayMethod->AcceptsCount(Count))
                    Fail(N.At, "wrong argument count for Array." + MemberKey.Literal.AsString());
                for (unsigned I = 0; I < Count; ++I) {
                    auto& Arg = *N.Children[I + 1];
                    if (Arg.ByRef) Fail(Arg.At, "array methods take arguments by value");
                    auto P = Resolve(ArrayMethod->Parameters[I]);
                    auto Actual = AnalyzeAs(Arg, P);
                    if (Actual != "byte" || std::string_view(ArrayMethod->Parameters[I]) != "number")
                        Check(Arg.At, P, Actual);
                }
                return Read(N, Result, ArrayMethod->Action == ArrayMembers::Operation::Pop);
            }
            bool Qualified = Owner.starts_with("#");
            auto Instance = Qualified ? Owner.substr(1) : Owner;
            auto It = Types.find(BaseName(Instance));
            auto& Key = *Member->Children[1];
            if (Qualified && Enums.contains(Owner.substr(1))) {
                const auto& E = *Enums.at(Owner.substr(1));
                if (Call || Writing || Key.Kind != NodeKind::Literal ||
                    Key.Literal.GetType() != ValueType::String) {
                    Fail(Key.At, "expected read-only enum member");
                }
                auto Entry = std::ranges::find(E.Entries, Key.Literal.AsString(), &EnumEntry::Name);
                if (Entry == E.Entries.end()) {
                    Fail(Key.At, "unknown enum member");
                }
                Member->Kind = NodeKind::Literal;
                Member->Literal = Value::Number(Entry->Value);
                Member->Type = E.Name;
                Member->Children.clear();
                return E.Name;
            }
#ifdef FEATHER_ENABLE_FFI
            if (Foreign::IsCallback(Owner) && !Writing && !Call && Key.Kind == NodeKind::Literal &&
                Key.Literal.GetType() == ValueType::String && Key.Literal.AsString() == "LastError") return "Error";
#endif
            if (Owner == "Error") {
                if (Writing || Call || Key.Kind != NodeKind::Literal || Key.Literal.GetType() != ValueType::String ||
                    Key.Literal.AsString() != "message") Fail(Key.At, "Error exposes only its read-only message");
                return "string";
            }
            if (Owner == "string" && Key.Kind == NodeKind::Literal && Key.Literal.GetType() == ValueType::String) {
                const auto& Name = Key.Literal.AsString();
                if (GetterType && (Name == "Length" || StringMembers::Find(Name))) Fail(Key.At, "read-only string member");
                if (Name == "Length" && !Call && !Writing) { Member->Builtin = Op::StringLength; return "number"; }
                if (auto* Method = StringMembers::Find(Name); Method && !Writing) {
                    if (!Call) return BuiltinSignature(*Method, std::identity{});
                    N.BuiltinMethod = uint16_t(Method->Action);
                    N.Builtin = Method->Action == StringMembers::Op::ByteAt ? Op::StringByteAt : Op::CallStringMethod;
                    auto Count = N.Children.size() - 1;
                    if (!Method->AcceptsCount(Count))
                        Fail(N.At, Method->Action == StringMembers::Op::ByteAt ? "string.ByteAt received the wrong number of arguments"
                                                                             : "wrong argument count for string." + Name);
                    for (size_t I = 0; I < Count; ++I) {
                        auto& Arg = *N.Children[I + 1];
                        if (Arg.ByRef) Fail(Arg.At, "string methods take arguments by value");
                        auto Actual = Analyze(Arg);
                        if (Method->Action == StringMembers::Op::ByteAt) {
                            if (Actual != "number" && Actual != "byte") Fail(Arg.At, "string.ByteAt expects a number argument");
                            Read(Arg, Actual, true); // Preserve the index proof across erased calls and field reads.
                        } else Check(Arg.At, Method->Parameters[I], Actual);
                    }
                    return Method->Result;
                }
            }
            if (GetterType && Owner == "Array" && Key.Kind == NodeKind::Literal && Key.Literal.GetType() == ValueType::String)
                Fail(Key.At, "read-only Array member");
            if (!Call && Owner == "Array" && !Writing && Key.Kind == NodeKind::Literal &&
                Key.Literal.GetType() == ValueType::String && Key.Literal.AsString() == "Length") {
                Member->ArrayReceiver = Contract(Owner);
                return "number";
            }
            if (Owner.starts_with("Array<")) {
                if (!Call) Member->ArrayReceiver = Contract(Owner);
                auto Element = Arguments(Owner).front();
                if (Key.Kind == NodeKind::Literal && Key.Literal.GetType() == ValueType::String) {
                    auto Name = Key.Literal.AsString();
                    if (Name == "Length" && !Writing && !Call) return "number";
                    Fail(Key.At, "unknown or read-only Array member " + Name);
                }
                auto K = Analyze(Key);
                if (K != "byte") Check(Key.At, "number", K);
                if (Call) return CallResult(N, Element);
                return Element;
            }
            if (Owner == "ByteBuffer") {
                if (Key.Kind != NodeKind::Literal || Key.Literal.GetType() != ValueType::String)
                    Fail(Key.At, "ByteBuffer member requires a name");
                const auto& Name = Key.Literal.AsString();
                if (Writing) Fail(Key.At, "cannot assign to ByteBuffer member");
                if (Name == "Length" && !Call) {
                    if (Member->At.Kind == TokenKind::Dot) Member->Builtin = Op::ByteBufferLength;
                    return "number";
                }
                auto* Method = BufferMembers::Find(Name);
                if (!Method) Fail(Key.At, "unknown ByteBuffer member " + Name);
                if (!Call) return BuiltinSignature(*Method, std::identity{});
                const auto Count = N.Children.size() - 1;
                N.BuiltinMethod = uint16_t(Method->Operation);
                if (Member->At.Kind == TokenKind::Dot)
                    N.Builtin = Method->Operation == BufferMembers::Op::Get ? Op::ByteBufferGet :
                                Method->Operation == BufferMembers::Op::Set ? Op::ByteBufferSet : Op::CallBufferMethod;
                if (Count < Method->Required || Count > Method->Count)
                    Fail(Key.At, "wrong argument count for ByteBuffer." + Name);
                for (size_t I = 0; I < Count; ++I) {
                    auto& Arg = *N.Children[I + 1];
                    if (Arg.ByRef) Fail(Arg.At, "ByteBuffer methods take arguments by value");
                    auto Actual = Analyze(Arg);
                    if (Actual == "byte" && std::string_view(Method->Parameters[I]) == "number") continue;
                    Check(Arg.At, Method->Parameters[I], Actual);
                }
                return Method->Result;
            }
            if (It != Types.end()) {
                bool Known = Key.Kind == NodeKind::Literal && Key.Literal.GetType() == ValueType::String;
                auto& T = View(Instance);
                const bool NativeIndex = T.Ast->NativeModule && Member->At.Kind == TokenKind::LeftBracket &&
                    T.Methods.contains(Writing ? "meta:index_set" : "meta:index");
                auto Name = Known && !NativeIndex ? Key.Literal.AsString() : std::string{};
                if (Name.starts_with("meta:")) Fail(Key.At, "metamethods require operator syntax");
                if (Name == "#ctor") Fail(Key.At, "constructor requires class name");
                CheckMember(Key.At, T, Name);
                bool Checked = T.Erased;
                auto Method = T.Methods.find(Name);
                if (Method == T.Methods.end()) {
                    if (Qualified) Fail(Key.At, "unknown member " + Name);
                    if (Known && T.Fields.contains(Name)) {
                        if (!Call && !T.Ast->NativeModule && Member->At.Kind == TokenKind::Dot) {
                            Member->FixedOwner = static_cast<std::uint16_t>(T.Index);
                            if (Instance.find('<') != Instance.npos) Member->ReceiverApplication = Contract(Instance);
                        }
                        return Call ? CallResult(N, T.Fields.at(Name)) : Read(N, T.Fields.at(Name), Checked && (!Writing || GetterType));
                    }
                    auto Hook = T.Methods.find(Writing ? "meta:index_set" : "meta:index");
                    if (Hook == T.Methods.end()) Fail(Key.At, "unknown member " + Name);
                    CheckMember(Key.At, T, Hook->first);
                    ResolveMethodResult(Hook->second);
                    const auto& F = *Hook->second.Ast;
                    auto KeyType = Analyze(Key);
                    Check(Key.At, F.ParameterTypes[0], KeyType);
                    auto Result = Writing ? F.ParameterTypes[1] : F.ReturnType;
                    // A runtime string key can select a field with a different type.
                    if (!Known && !NativeIndex && (KeyType == "string" || KeyType == "dynamic") &&
                        std::any_of(T.Fields.begin(), T.Fields.end(),
                            [&](const auto& Field) { return !SameType(Field.second, Result); }))
                        Result = "dynamic";
                    if (GetterType) {
                        auto Getter = T.Methods.find("meta:index");
                        if (Getter == T.Methods.end()) Fail(Key.At, "compound assignment requires meta:index");
                        CheckMember(Key.At, T, Getter->first);
                        ResolveMethodResult(Getter->second);
                        const auto& G = *Getter->second.Ast;
                        Check(Key.At, G.ParameterTypes[0], KeyType);
                        *GetterType = Read(N, G.ReturnType, Checked);
                        if (!Known && !NativeIndex && (KeyType == "string" || KeyType == "dynamic") &&
                            std::any_of(T.Fields.begin(), T.Fields.end(), [&](const auto& Field) {
                                return !SameType(Field.second, G.ReturnType);
                            })) *GetterType = "dynamic";
                    }
                    if (Writing) return Result;
                    return Call ? CallResult(N, Result) : Read(N, Result, Checked);
                }
                auto& M = Method->second;
                ResolveMethodResult(M);
                if (Writing) Fail(Key.At, "cannot assign to a method");
                if (M.Ast->Static && !Qualified) Fail(Key.At, "static method requires class name");
                if (!M.Ast->Static && Qualified && Call) Fail(Key.At, "member method requires Invoke");
                if (!M.Ast->Static && !Qualified && !Call) Fail(Key.At, "use class name for method reference");
                if (Qualified && M.Ast->Static && (Instance.find('<') != Instance.npos || T.Erased))
                    Member->FactoryType = Contract(Instance);
                if (Call) CheckArgs(N, *M.Ast);
                if (Call && Qualified && M.Ast->Static && M.Owner == BaseName(Instance)) {
                    N.ReceiverApplication = MethodApplication(M, Instance);
                }
                if (Call && Qualified && M.Ast->Static && T.Ast->NativeModule && !Member->FactoryType) {
                    const auto& Decl = *M.Ast;
                    auto Scalar = [](const std::string& S) { return S == "number" || S == "bool"; };
                    auto Count = static_cast<unsigned>(Decl.ParameterTypes.size());
                    if (Decl.NativeParameters && Decl.RestType.empty() &&
                        Count <= NativeScalarAbi::MaxArguments && Count + 1 == N.Children.size() &&
                        Scalar(Decl.ReturnType) && std::ranges::all_of(Decl.ParameterTypes, Scalar)) {
                        unsigned Mask = Decl.ReturnType == "bool";
                        for (unsigned J = 0; J < Count; ++J)
                            Mask |= unsigned(Decl.ParameterTypes[J] == "bool") << (J + 1);
                        N.ScalarAbi = NativeScalarAbi::Encode(Count, Mask);
                    }
                }
                if (Call && !Qualified) {
                    auto Receiver = std::move(Member->Children[0]);
                    const auto& Access = Program.Classes[T.Index].Access;
                    if (!T.Ast->NativeModule && ((Access.contains(Name) && Access.at(Name).Level == Visibility::Private) ||
                        FixedDispatch(T, Name))) {
                        N.DirectTarget = static_cast<std::uint16_t>(M.Body);
                        N.ReceiverApplication = MethodApplication(M, Instance);
                    }
                    N.Children[0] = std::move(Receiver);
                    N.Kind = NodeKind::VirtualCall; N.Name = Name;
                    if (!T.Ast->NativeModule) N.FixedOwner = static_cast<std::uint16_t>(T.Index);
                } else if (!T.Ast->NativeModule) {
                    Member->Kind = M.Ast->Static ? NodeKind::FunctionRef : NodeKind::MethodRef;
                    Member->Index = M.Body;
                    if (!M.Ast->Static) {
                        auto& Declaring = Types.at(M.Owner);
                        auto& Layout = Program.Classes[Declaring.Index];
                        bool Private = Layout.Access.contains(Name) && Layout.Access.at(Name).Level == Visibility::Private;
                        if (!Private) {
                            auto [It, New] = Layout.MethodReferences.try_emplace(Name);
                            if (New) It->second = MakeWrapper(*Declaring.Ast, *Declaring.Methods.at(Name).Ast);
                            Member->Index = It->second;
                        }
                    }
                }
                return Call ? Read(N, M.Ast->ReturnType, Checked) : (M.Ast->Static ? Signature(*M.Ast) : "&" + Instance + "." + Name);
            }
            if (Owner.starts_with("&") && Key.Kind == NodeKind::Literal && Key.Literal.GetType() == ValueType::String) {
                if (Key.Literal.AsString() != "Invoke") Fail(Key.At, "member method requires Invoke");
                if (Call) {
                    auto Dot = Owner.rfind('.');
                    auto Declaring = Owner.substr(1, Dot - 1);
                    const auto& Method = *View(Declaring).Methods.at(Owner.substr(Dot + 1)).Ast;
                    if (N.Children.size() < 2) Fail(Key.At, "Invoke requires a receiver");
                    Check(Key.At, Declaring, Analyze(*N.Children[1]));
                    CheckArgs(N, Method, 2);
                    return Read(N, Method.ReturnType, Declaring.find('<') != Declaring.npos);
                }
                auto Dot = Owner.rfind('.');
                auto Declaring = Owner.substr(1, Dot - 1);
                auto Type = FunctionType::Parse(Signature(*View(Declaring).Methods.at(Owner.substr(Dot + 1)).Ast));
                Type.Parameters.insert(Type.Parameters.begin(), Declaring);
                return Type.Text();
            }
            if (Owner == "object" || Owner == "Array") {
                auto Index = Analyze(Key);
                if (Owner == "Array" && Index != "byte") Check(Key.At, "number", Index);
                if (Call) Fail(Key.At, "cast member to a function signature or use vm.Invoke");
                if (Owner == "Array") Member->ArrayReceiver = Contract(Owner);
                return "dynamic";
            }
            Fail(Key.At, "unknown member of " + Owner);
        }
        if (Call) {
            auto Target = Analyze(*N.Children[0]);
            if (Types.contains(BaseName(Target))) return CallResult(N, Target);
            if (Target.starts_with("callback(")) Fail(N.At, "native callback addresses can only be called by native code");
            if (Target.starts_with("(")) return CallSignature(N, Target);
            if (Target == "dynamic" || Target.starts_with("&")) Fail(N.At, "explicit cast or Invoke required");
            Fail(N.At, "value is not callable; cast to a function signature or use vm.Invoke");
        }
        if (N.Kind == NodeKind::AnonymousFunction) {
            Scope Captures;
            for (size_t I = 0; I < N.Children.size(); ++I) {
                auto& Expr = *N.Children[I];
                if (Expr.BareCapture && !std::ranges::any_of(Scopes, [&](const auto& S) { return S.contains(Expr.Name); }))
                    Fail(Expr.At, Expr.Name == "this" ? "this capture requires an instance method" : "capture requires an enclosing local: " + Expr.Name);
                Captures.emplace(N.Function->Captures[I], Analyze(Expr));
            }
            auto Saved = std::exchange(Scopes, {std::move(Captures)});
            auto Ret = ReturnType;
            Body(*N.Function);
            auto StaticSignature = Signature(*N.Function);
            if (CurrentClass && !Parameters.empty()) {
                auto Self = CurrentClass->At.Text + "<";
                for (const auto& Param : Parameters) Self += Param + ",";
                Self.back() = '>';
                N.FactoryType = Contract(Self);
            }
            auto ScopeName = CurrentClass ? CurrentClass->At.Text : "";
            N.Function->DeclaredType = DeclarationType(Program, *N.Function, ScopeName);
            if (!N.Function->RestType.empty()) N.Function->DeclaredRest = Program.AddType(N.Function->RestType, ScopeName);
            EraseSignature(*N.Function, Parameters);
            ReturnType = Ret;
            Scopes = std::move(Saved);
            return StaticSignature;
        }
        if (N.Kind == NodeKind::Binary || N.Kind == NodeKind::Unary) {
            auto Left = Analyze(*N.Children[0]);
            auto Right = N.Children.size() == 2 ? Analyze(*N.Children[1]) : Left;
            if ((Left == "byte" || Left == "number") && (Right == "byte" || Right == "number")) {
                N.PromoteLeft = Left == "byte";
                N.PromoteRight = Right == "byte";
            }
            return OperatorResult(N, Left, Right);
        }
        for (auto& Child : N.Children) Analyze(*Child);
        switch (N.Kind) {
        case NodeKind::Object: return "object";
        case NodeKind::Byte: return "byte";
        case NodeKind::Expression: case NodeKind::QuickLine: case NodeKind::Break: case NodeKind::Continue:
        case NodeKind::If: case NodeKind::While: case NodeKind::For: return "void";
        default: Fail(N.At, "missing type for expression");
        }
    }
    std::string OperatorResult(Node& N, const std::string& Left, const std::string& Right) {
        if (N.Operator == TokenKind::Not) return "bool";
        if (N.Operator == TokenKind::And || N.Operator == TokenKind::Or) {
            Check(N.At, "bool", Left);
            Check(N.At, "bool", Right);
            return "bool";
        }
        bool Comparison = N.Operator == TokenKind::Equal || N.Operator == TokenKind::NotEqual ||
                          N.Operator == TokenKind::Less || N.Operator == TokenKind::LessEqual ||
                          N.Operator == TokenKind::Greater || N.Operator == TokenKind::GreaterEqual;
        if (Enums.contains(Left) || Enums.contains(Right)) {
            if (!Comparison || !SameType(Left, Right)) {
                Fail(N.At, "enum operands require comparison between members of the same enum");
            }
        }
        if ((std::ranges::find(Parameters, Left) != Parameters.end() || std::ranges::find(Parameters, Right) != Parameters.end()) &&
            N.Operator != TokenKind::Equal && N.Operator != TokenKind::NotEqual)
            Fail(N.At, "cast an unconstrained type parameter before applying an operator");
        if (Left == "dynamic" || Right == "dynamic") {
            Fail(N.At, "cast dynamic before applying an operator");
        }
        if (Comparison) return "bool";
        if ((Left == "number" || Left == "byte") && (Right == "number" || Right == "byte")) return "number";
        if (N.Operator == TokenKind::Plus && Left == "string" && Right == "string") {
            N.StringAddition = true;
            return "string";
        }
        Fail(N.At, "invalid operands");
    }
    // Track transfers separately from ordinary completion. Only the construct
    // that owns a transfer can turn it back into a reachable continuation.
    using Transfers = std::unordered_set<const Node*>;
    static bool FallsThrough(const Node& N) {
        Transfers Exits;
        return FallsThrough(N, Exits);
    }
    static bool FallsThrough(const Node& N, Transfers& Exits) {
        const auto& C = N.Children;
        switch (N.Kind) {
        case NodeKind::Return: case NodeKind::Throw:
            if (!C.empty()) FallsThrough(*C[0], Exits);
            return false;
        case NodeKind::Out: case NodeKind::Break: case NodeKind::Continue:
            if (C.empty() || FallsThrough(*C[0], Exits)) Exits.insert(&N);
            return false;
        case NodeKind::If: {
            if (!FallsThrough(*C[0], Exits)) return false;
            if (C[0]->Kind == NodeKind::Literal) {
                if (C[0]->Literal.IsTruthy()) return FallsThrough(*C[1], Exits);
                return C.size() < 3 || FallsThrough(*C[2], Exits);
            }
            bool Then = FallsThrough(*C[1], Exits);
            bool Else = C.size() < 3 || FallsThrough(*C[2], Exits);
            return Then || Else;
        }
        case NodeKind::Try: {
            if (N.HasFinally && !FallsThrough(*C.back(), Exits)) return false;
            bool Body = FallsThrough(*C[0], Exits);
            bool Catch = !N.Name.empty() && FallsThrough(*C[1], Exits);
            return Body || Catch;
        }
        case NodeKind::Select: case NodeKind::SelectValue: {
            if (!FallsThrough(*C[0], Exits)) return false;
            bool Testing = true, Next = false;
            const Node* Default = nullptr;
            for (size_t I = 1; I < C.size(); ++I) {
                const auto& Arm = C[I]->Children;
                bool Reachable = false;
                for (size_t J = 0; J + 1 < Arm.size(); ++J) {
                    if (Arm[J]->Children.empty()) Default = Arm.back().get();
                    else if (Testing) {
                        Testing = FallsThrough(*Arm[J]->Children[0], Exits);
                        Reachable |= Testing;
                    }
                }
                if (Reachable) {
                    if (FallsThrough(*Arm.back(), Exits)) Next = true;
                    if (Default == Arm.back().get()) Default = nullptr;
                }
            }
            if (Testing && (Default ? FallsThrough(*Default, Exits) : !N.Exhaustive)) Next = true;
            return std::erase_if(Exits, [&](auto* E){ return E->Target == &N; }) != 0 || Next;
        }
        case NodeKind::For: case NodeKind::While: {
            if (!FallsThrough(*C[0], Exits)) return false;
            if (C[0]->Kind == NodeKind::Literal && !C[0]->Literal.IsTruthy()) return true;
            bool Repeats = FallsThrough(*C.back(), Exits);
            if (std::erase_if(Exits, [&](auto* E){ return E->Target == &N && E->Kind == NodeKind::Continue; }))
                Repeats = true;
            if (Repeats && N.Kind == NodeKind::For) FallsThrough(*C[1], Exits);
            bool CanBreak = std::erase_if(Exits, [&](auto* E){ return E->Target == &N; }) != 0;
            return CanBreak || C[0]->Kind != NodeKind::Literal;
        }
        case NodeKind::Binary:
            if (N.Operator == TokenKind::And || N.Operator == TokenKind::Or) {
                if (!FallsThrough(*C[0], Exits)) return false;
                if (C[0]->Kind == NodeKind::Literal) {
                    bool Skip = C[0]->Literal.IsTruthy() == (N.Operator == TokenKind::Or);
                    return Skip || FallsThrough(*C[1], Exits);
                }
                FallsThrough(*C[1], Exits);
                return true;
            }
            [[fallthrough]];
        default:
            for (const auto& Child : C) if (!FallsThrough(*Child, Exits)) return false;
            return true;
        }
    }
    void AnalyzeNamed(FunctionAst& F, ClassAst* Owner = nullptr) {
        if (!AnalyzedFunctions.insert(&F).second) return;
        auto SavedScopes = std::exchange(Scopes, {});
        auto SavedReturn = std::move(ReturnType);
        auto SavedParameters = std::exchange(Parameters, {});
        auto* SavedClass = std::exchange(CurrentClass, Owner);
        if (Owner) {
            Parameters = Owner->TypeParameters;
            if (!F.Static) {
                auto Self = Owner->At.Text;
                if (!Parameters.empty()) {
                    Self += "<";
                    for (const auto& P : Parameters) Self += P + ",";
                    Self.back() = '>';
                }
                Scopes.emplace_back()["this"] = Self;
            }
        }
        Body(F);
        CurrentClass = SavedClass;
        Parameters = std::move(SavedParameters);
        ReturnType = std::move(SavedReturn);
        Scopes = std::move(SavedScopes);
    }
    void Body(FunctionAst& F) {
        auto* SavedFunction = std::exchange(CurrentFunction, &F);
        ReturnInference Result;
        auto* Enclosing = Inferred;
        Inferred = !NativeDeclarations && F.ReturnType.empty() ? &Result : nullptr;
        if (!F.ReturnType.empty()) ValidateType(F.At, F.ReturnType, true);
        if (!F.RestType.empty()) ValidateType(F.At, F.RestType);
        for (std::size_t I = 0; I < F.ParameterTypes.size(); ++I) {
            if (F.ParameterTypes[I].empty()) Fail(F.At, "parameter " + F.Parameters[I] + " requires a type");
            ValidateType(F.At, F.ParameterTypes[I]);
            if (F.Defaults[I]) {
                auto Default = LiteralType(*F.Defaults[I]);
                const auto& Param = F.ParameterTypes[I];
                bool OptionalValue = NativeDeclarations && Default == "null" &&
                    (Param == "number" || Param == "Array" || Param.starts_with("Array<"));
                if (!OptionalValue) Check(F.At, Param, Default);
            }
        }
        ReturnType = F.ReturnType;
        Scopes.emplace_back();
        for (std::size_t I = 0; I < F.Parameters.size(); ++I) Scopes.back()[F.Parameters[I]] = F.ParameterTypes[I];
        Analyze(*F.Body);
        Scopes.pop_back();
        if (!NativeDeclarations && F.ForeignSignature.empty() && !F.ReturnType.empty() &&
            F.ReturnType != "void" && F.ReturnType != "dynamic" && FallsThrough(*F.Body))
            Fail(F.At, "missing return for " + F.ReturnType);
        if (Inferred) {
            if (Result.Ambiguous || (Result.Type && *Result.Type != "void" && FallsThrough(*F.Body)))
                Fail(F.At, "cannot infer return type for " + F.Name + "; specify a result type");
            F.ReturnType = Result.Type.value_or("void");
        }
        Inferred = Enclosing;
        CurrentFunction = SavedFunction;
    }
public:
    ClassAnalysis(ProgramAst& Ast, Module& Program, bool NativeDeclarations)
        : NativeDeclarations(NativeDeclarations), Ast(Ast), Program(Program) {}
    void Import(const DeclarationResolver& Resolve) {
        for (auto& S : Ast.Statements) {
            if (S->Kind != NodeKind::Var || S->Children.empty()) continue;
            const auto& Import = *S->Children[0];
            if (Import.Kind != NodeKind::Import) continue;
            if (Import.Name == "vm") {
                DeclareBuiltin(S->Name, "SetModulePaths", {"Array"}, "bool");
                DeclareBuiltin(S->Name, "GetModulePaths", {}, "Array");
                DeclareBuiltin(S->Name, "GetArgumentCount", {}, "number");
                DeclareBuiltin(S->Name, "GetArgument", {"number"}, "dynamic");
                DeclareBuiltin(S->Name, "Invoke", {"dynamic","Array"}, "dynamic");
                DeclareBuiltin(S->Name, "Bind", {"dynamic","dynamic","dynamic"}, "Function");
                DeclareBuiltin(S->Name, "RawSet", {"dynamic","dynamic","dynamic"}, "dynamic");
                ImportedValues.emplace(S->Name + ".GC", "builtin:vm.GC");
                auto& Run = ImportedFunctions["builtin:vm.GC.RunSuppressed"];
                Run.Parameters = {"fn"};
                Run.ParameterTypes = {"dynamic"};
                Run.Defaults.resize(1);
                Run.ReturnType = "dynamic";
                ImportedFunctions["builtin:vm.GC.Collect"].ReturnType = "void";
                ImportedFunctions["builtin:vm.GC.Stats"].ReturnType = "object";
                auto& Summary = ImportedFunctions["builtin:vm.GC.HeapSummary"];
                Summary.Parameters = {"limit"};
                Summary.ParameterTypes = {"number"};
                Summary.Defaults.resize(1);
                Summary.Defaults[0] = Value::Number(20);
                Summary.ReturnType = "Array";
                continue;
            }
            if (Import.Name == "type") {
                for (std::string Name : {"Of", "From", "Is"}) {
                    auto& Function = ImportedFunctions[S->Name + "." + Name];
                    Function.Parameters = Name == "Is" ? std::vector<std::string>{"value","target"} :
                        std::vector<std::string>{"value"};
                    Function.ParameterTypes.resize(Function.Parameters.size(), "dynamic");
                    Function.Defaults.resize(Function.Parameters.size());
                    Function.ReturnType = Name == "Is" ? "bool" : "descriptor:Descriptor";
                }
                for (auto [Member, Name] : ReflectionTypes::Builtins)
                    ImportedValues.emplace(S->Name + "." + Member, std::string("descriptor:") + Name);
                continue;
            }
            if (!Resolve) continue;
            auto Dependency = Resolve(Import.Name);
            if (!Dependency) continue;
            const auto& Module = *Dependency->Program;
            auto Fingerprint = Module.BytecodeStripped ? Module.OriginalProgramFingerprint
                                                       : Module::Fingerprint(SerializeProgram(*Dependency));
            auto Exported = [&](const std::string& Name) {
                return std::ranges::find(Dependency->Exports, Name.substr(0, Name.find('.'))) != Dependency->Exports.end();
            };
            auto ResolveOrigin = [](std::string_view ImportName, std::string_view DefPath) -> std::string {
                bool Relative = ImportName.starts_with("./") || ImportName.starts_with("../");
                auto Path = FileModulePath::FromUtf8(ImportName);
                if (!DefPath.empty()) {
                    bool DefRel = DefPath.starts_with("./") || DefPath.starts_with("../");
                    auto Def = FileModulePath::FromUtf8(DefPath);
                    if (DefRel) {
                        Path = Path.parent_path() / Def;
                        Relative = true;
                    } else {
                        Path = Def;
                        Relative = false;
                    }
                }
                if (FileModulePath::IsScriptFile(Path)) Path.replace_extension();
                auto Norm = Path.lexically_normal();
                auto Text = FileModulePath::ToUtf8(Norm);
                std::replace(Text.begin(), Text.end(), '\\', '/');
                if (Relative && !Text.starts_with("./") && !Text.starts_with("../") && !Norm.is_absolute())
                    Text.insert(0, "./");
                return Text;
            };
            std::unordered_map<std::string, std::string> QualifiedNames;
            for (const auto& E : Module.Enums) QualifiedNames.emplace(E.Name, S->Name + "." + E.Name);
            for (const auto& T : Module.Classes) {
                if (T.PartialImport) continue;
                auto Path = ResolveOrigin(Import.Name, T.DefinitionPath);
                auto Name = S->Name + "." + T.Name;
                DefinitionKey Key{T.NativeModule.has_value(), T.NativeModule.value_or(NativeModuleGuid{}).Bytes,
                    T.NativeModule ? "" : std::move(Path),
                    T.DefinitionName.empty() ? T.Name : T.DefinitionName,
                    T.NativeModule ? 0 : T.ImportAlias.empty() ? Fingerprint : T.DefinitionFingerprint};
                auto [It, New] = Definitions.emplace(std::move(Key), Name);
                if (!New) Aliases.emplace(Name, std::pair{It->second, Fingerprint});
                QualifiedNames.emplace(T.Name, It->second);
                if (Exported(T.Name)) PublicTypes.insert(Name);
            }
            for (const auto& [Name, Route] : Module.ClassAliases) {
                if (!Exported(Name)) continue;
                auto Path = S->Name + "." + Name;
                Aliases.emplace(Path, std::pair{Canonical(S->Name + "." + Route.first), Fingerprint});
                PublicTypes.insert(Path);
            }
            auto Qualify = [&](const std::string& Name) {
                return MapTypeNames(Name, [&](const std::string& Part) {
                    auto It = QualifiedNames.find(Part);
                    return It == QualifiedNames.end() ? Part : It->second;
                });
            };
            for (const auto& [Name, Type] : Dependency->NativeValueTypes)
                ImportedValues.emplace(S->Name + "." + Name, Qualify(Type));
            for (const auto& Name : Dependency->Exports) {
                if (auto Binding = Module.Bindings.find(Name); Binding != Module.Bindings.end() &&
                    Binding->second.Kind == BindingKind::Var && !Dependency->NativeDeclaration)
                    ImportedVariables.emplace(S->Name + "." + Name, Qualify(Module.TypeName(Binding->second.Target)));
                auto It = Dependency->Functions.find(Name);
                if (It == Dependency->Functions.end()) continue;
                const auto& Proto = *Module.Constants[It->second].Function;
                auto& F = ImportedFunctions[S->Name + "." + Name];
                if (!Dependency->NativeDeclaration && Module.Bindings.contains(Name) &&
                    Module.Bindings.at(Name).Kind == BindingKind::Def) {
                    ImportRefs.emplace(S->Name + "." + Name, FunctionImport{S->Name, Name, Module.Bindings.at(Name).Target, Fingerprint, Proto.ProvenResult});
                }
                F.NativeParameters = Dependency->NativeDeclaration;
                F.RestType = Qualify(Proto.RestType); F.ReturnType = Qualify(Proto.ReturnType); F.Defaults = Proto.Defaults;
                for (std::size_t I = 0; I < Proto.ParameterCount; ++I) {
                    F.Parameters.push_back("arg" + std::to_string(I));
                    auto Type = Qualify(Proto.ParameterTypes[I]);
#ifdef FEATHER_ENABLE_FFI
                    if (Type.starts_with("ffi ")) {
                        auto Abi = Type.substr(4);
                        F.AbiParameters.resize(Proto.ParameterCount);
                        F.AbiParameters[I] = Abi;
                        auto* Entry = Foreign::Lookup(Abi.starts_with("byref ") ? Abi.substr(6) : Abi);
                        if (Foreign::IsCallback(Abi)) Type = Abi;
                        else if (Entry) Type = Entry->Script;
                        else Fail(S->At, "invalid imported ABI type");
                    }
#endif
                    if (Type.starts_with("byref ")) { F.ReferenceParameters.insert(F.Parameters.back()); Type = Qualify(Type.substr(6)); }
                    F.ParameterTypes.push_back(Type);
                }
                if (Proto.DeclaredType) {
                    const auto& Sig = Module.Types.at(*Proto.DeclaredType);
                    auto RestoreApplied = [&](std::string& Target, TypeId Id) {
                        auto T = Module.TypeName(Id);
                        if (T.find('<') != T.npos) Target = Qualify(T.starts_with("byref ") ? T.substr(6) : T);
                    };
                    RestoreApplied(F.ReturnType, Sig.Children.back());
                    for (size_t I = 0; I < F.ParameterTypes.size(); ++I) RestoreApplied(F.ParameterTypes[I], Sig.Children.at(I));
                    if (Proto.DeclaredRest) RestoreApplied(F.RestType, *Proto.DeclaredRest);
                }
            }
            for (auto E : Module.Enums) {
                E.DefinitionPath = ResolveOrigin(Import.Name, E.DefinitionPath);
                if (E.DefinitionName.empty()) {
                    E.DefinitionName = E.Name;
                }
                E.ImportName = E.Name;
                E.ImportAlias = S->Name;
                E.ImportFingerprint = Fingerprint;
                E.Name = Qualify(E.ImportName);
                if (Exported(E.ImportName)) {
                    PublicTypes.insert(E.Name);
                }
                Ast.Enums.emplace_back(S->At, std::move(E));
            }
            for (const auto& T : Module.Classes) {
                if (T.PartialImport) continue;
                if (Aliases.contains(S->Name + "." + T.Name)) continue;
                auto& C = Ast.Classes.emplace_back();
                C.At = S->At; C.At.Text = S->Name + "." + T.Name; C.Interface = T.Interface;
                const auto* Schema = T.Signature ? &*T.Signature : nullptr;
                if (Schema) C.TypeParameters = Schema->Parameters;
                for (const auto& [Name, A] : T.Access)
                    C.Access.emplace(Name, MemberAccess{A.Level, Qualify(A.Owner)});
                if (!T.DirectParent.empty()) C.ImportedParent = Qualify(T.DirectParent);
                C.ImportedPrefix = T.InheritedFields;
                C.ImportedMethodOrder = T.DeclaredMethods;
                C.NativeModule = T.NativeModule;
                C.Alias = S->Name; C.ImportedName = T.Name; C.Fingerprint = Fingerprint;
                C.DefinitionFingerprint = T.ImportAlias.empty() ? Fingerprint : T.DefinitionFingerprint;
                C.DefinitionPath = ResolveOrigin(Import.Name, T.NativeModule ? std::string_view{} : std::string_view{T.DefinitionPath});
                C.DefinitionName = T.DefinitionName.empty() ? T.Name : T.DefinitionName;
                if (Exported(T.Name))
                    PublicTypes.insert(C.At.Text);
                for (const auto& Name : Schema ? Schema->Supertypes : T.Supertypes) C.ImportedSupers.push_back(Qualify(Name));
                if (T.NativeModule && Schema) for (const auto& [Name, Type] : Schema->Fields) {
                    auto Field = Make(NodeKind::Var, C.At);
                    Field->Name = Name;
                    Field->Type = Qualify(Type);
                    C.Fields.push_back(std::move(Field));
                }
                for (const auto& F : T.Fields) {
                    auto Field = Make(NodeKind::Var, C.At); Field->Name = F.Name; Field->Type = Qualify(Schema ? Schema->Fields.at(F.Name) : F.Type);
                    C.ImportedFields.push_back({F.Name, Qualify(F.Type), F.Default, {}, F.Initializer});
                    C.Fields.push_back(std::move(Field));
                }
                if ((T.NativeModule || T.Interface) && Schema) {
                    for (const auto& [Name, Sig] : Schema->Methods) {
                        auto& M = C.Methods.emplace_back();
                        M.At = C.At; M.Name = Name; M.Static = Sig.Static; M.NativeParameters = T.NativeModule.has_value();
                        M.ReturnType = Qualify(Sig.Result); M.RestType = Qualify(Sig.Rest);
                        M.Defaults = Sig.Defaults;
                        for (const auto& P : Sig.Parameters) {
                            auto Arg = "arg" + std::to_string(M.Parameters.size());
                            if (P.starts_with("byref ")) M.ReferenceParameters.insert(Arg);
                            M.ParameterTypes.push_back(Qualify(P.starts_with("byref ") ? P.substr(6) : P));
                            M.Parameters.push_back(std::move(Arg));
                        }
                    }
                    continue;
                }
                auto References = T.Methods;
                if (T.Constructor) References.emplace("#ctor", *T.Constructor);
                for (const auto* Table : {&T.StaticMethods, &std::as_const(References)}) {
                    bool Static = Table == &T.StaticMethods;
                    for (const auto& [Name, Index] : *Table) {
                        const auto& Proto = *Module.Constants[Index].Function;
                        auto& M = C.Methods.emplace_back();
                        M.NativeParameters = C.NativeModule.has_value();
                        M.RestType = Qualify(Proto.RestType);
                        M.At = C.At; M.Name = Name; M.Static = Static; M.ReturnType = Qualify(Proto.ReturnType);
                        for (std::size_t I = Static ? 0 : 1; I < Proto.ParameterCount; ++I) {
                            M.Parameters.push_back("arg" + std::to_string(I));
                            M.ParameterTypes.push_back(Qualify(Proto.ParameterTypes[I]));
                            auto& Type = M.ParameterTypes.back();
                            if (Type.starts_with("byref ")) { M.ReferenceParameters.insert(M.Parameters.back()); Type = Qualify(Type.substr(6)); }
                            M.Defaults.push_back(Proto.Defaults[I]);
                        }
                        if (Schema) {
                            const auto& Sig = Schema->Methods.at(Name);
                            M.ReturnType = Qualify(Sig.Result);
                            M.RestType = Qualify(Sig.Rest);
                            for (size_t I = 0; I < M.ParameterTypes.size(); ++I)
                                M.ParameterTypes[I] = Qualify(Sig.Parameters.at(I));
                        }
                    }
                }
            }
        }
    }
    static TypeId DeclarationType(Module& Program, const FunctionAst& Function, std::string_view Scope) {
        auto Signature = FunctionType{Function.ParameterTypes, Function.ReturnType};
        for (size_t I = 0; I < Signature.Parameters.size(); ++I) {
            auto& P = Signature.Parameters[I];
            if (Function.ReferenceParameters.contains(Function.Parameters[I])) P = "byref " + P;
        }
        return Program.AddType(Signature.Text(), Scope);
    }
    static void EraseSignature(FunctionAst& F, const std::vector<std::string>& Params) {
        for (auto& P : F.ParameterTypes) P = EraseType(P, Params);
        F.ReturnType = EraseType(F.ReturnType, Params);
        F.RestType = EraseType(F.RestType, Params);
    }
    void Run(EmissionContext& Emission, const GlobalDeclarations& HostGlobals) {
        Program.Classes.reserve(Ast.Classes.size());
        for (auto& F : Ast.Functions) NormalizeFunction(F);
        for (auto& S : Ast.Statements) NormalizeNode(*S);
        for (auto& [At, Name] : Ast.Aliases) Normalize(Name);
        for (const auto& [At, E] : Ast.Enums) {
            if (E.Name == "number" || E.Name == "bool" || E.Name == "string" || E.Name == "Function" ||
                E.Name == "Array" || E.Name == "Error" || E.Name == "void" || E.Name == "ByteBuffer" || E.Name == "this")
                Fail(At, "reserved type name");
            Enums.emplace(E.Name, &E);
            if (E.ImportAlias.empty()) Program.Enums.push_back(E);
        }
        for (const auto& S : Ast.Statements)
            if (S->Kind == NodeKind::Var && !S->Children.empty() && S->Children.front()->Kind == NodeKind::Import)
                Globals.emplace(S->Name, "module:" + S->Name);

        for (auto& C : Ast.Classes) {
            auto& T = Types.emplace(C.At.Text, Type{&C, UINT32_MAX}).first->second;
            T.Supertypes = C.ImportedSupers;
            if (C.Alias.empty()) {
                Allocate(T);
                Normalize(C.Parent);
                for (auto& Base : C.ColonBases) Normalize(Base);
                for (auto& Base : C.Interfaces) Normalize(Base);
                for (auto& F : C.Fields) NormalizeNode(*F);
                for (auto& M : C.Methods) NormalizeFunction(M);
            }
        }
        for (auto& C : Ast.Classes) {
            for (auto& Base : C.ColonBases) {
                auto It = Types.find(BaseName(Base));
                if (It != Types.end() && It->second.Ast->Interface) C.Interfaces.push_back(Base);
                else if (C.Parent.empty()) C.Parent = Base;
                else Fail(C.At, "multiple base classes");
            }
        }
        for (const auto& Name : Ast.QualifiedTypeReferences) {
            Retain(Canonical(Name.Text));
            if (Globals.contains(Name.Text.substr(0, Name.Text.find('.')))) {
                if (!PublicTypes.contains(Name.Text)) Fail(Name, "type is not exported: " + Name.Text);
            } else if (!Types.contains(Name.Text) && !Enums.contains(Name.Text)) Fail(Name, "unknown type " + Name.Text);
        }
        for (auto& C : Ast.Classes) {
            if (!C.Alias.empty()) continue;
            if (C.At.Text == "Function" || C.At.Text == "Array" || C.At.Text == "Error" || C.At.Text == "ByteBuffer" || C.At.Text == "this" || C.At.Text == "pointer" || C.At.Text == "dynamic" || C.At.Text == "number" ||
                C.At.Text == "string" || C.At.Text == "bool" || C.At.Text == "void") Fail(C.At, "reserved type name");
            CurrentClass = &C;
            Parameters = C.TypeParameters;
            for (const auto& P : Parameters)
                if (Types.contains(P) || Enums.contains(P) || P == "Array" || P == "string" || P == "number" ||
                    P == "bool" || P == "void" || P == "Error" || P == "Function" || P == "ByteBuffer")
                    Fail(C.At, "reserved type parameter " + P);
            if (!C.Parent.empty()) ValidateType(C.At, C.Parent);
            for (auto& I : C.Interfaces) ValidateType(C.At, I);
            for (auto& F : C.Fields) {
                PrepareFieldInitializer(C, *F);
                if (!F->Type.empty()) ValidateType(F->At, F->Type);
            }
            for (auto& M : C.Methods) {
                for (size_t I = 0; I < M.ParameterTypes.size(); ++I) {
                    if (M.ParameterTypes[I].empty()) Fail(M.At, "parameter " + M.Parameters[I] + " requires a type");
                    ValidateType(M.At, M.ParameterTypes[I]);
                }
                if (C.Interface && M.ReturnType.empty()) Fail(M.At, "interface method requires a result type");
                if (!M.RestType.empty()) ValidateType(M.At, M.RestType);
                if (!M.ReturnType.empty()) ValidateType(M.At, M.ReturnType, true);
            }
        }
        CurrentClass = nullptr;
        Parameters.clear();
        for (auto& [Name, Type] : Ast.Aliases) {
            ValidateType(Name, Type, true);
            TypeAliases.insert(Name.Text);
        }
        for (const auto& [Name, Spelling] : HostGlobals) {
            auto Type = Spelling;
            Normalize(Type);
            Token At{TokenKind::Name, Name, 0, 1, 1};
            if (Name.empty() || Type.empty()) Fail(At, "empty host global declaration");
            auto Tokens = Lexer(Name).Scan();
            if (Tokens.size() != 2 || Tokens[0].Kind != TokenKind::Name || Tokens[0].Text != Name)
                Fail(At, "invalid host global name: " + Name);
            ValidateType(At, Type);
            if (Type.starts_with("(") && FunctionType::Parse(Type).Text() != Type)
                Fail(At, "invalid host function signature: " + Type);
            if (Enums.contains(Name) || Types.contains(Name) || TypeAliases.contains(Name) ||
                std::any_of(Ast.Functions.begin(), Ast.Functions.end(), [&](const auto& F){ return F.Name == Name; }) ||
                std::any_of(Ast.Statements.begin(), Ast.Statements.end(), [&](const auto& S){ return S->Kind == NodeKind::Var && S->Name == Name; }))
                Fail(At, "host global conflicts with declaration: " + Name);
            Program.DeclareBinding(Name, BindingKind::Var, Program.AddType(Type));
            Globals.emplace(Name, Type);
        }
        for (auto& [_, T] : Types) if (T.Ast->Alias.empty()) Build(T);
        AnalyzeDispatch();
        for (auto& F : Ast.Functions) Functions[F.Name] = &F;
        for (auto& S : Ast.Statements)
            if (S->Kind == NodeKind::Var) Globals.emplace(S->Name, S->Type);
        for (auto& S : Ast.Statements) {
            Analyze(*S);
            if (S->Kind != NodeKind::Var) continue;
            if (!S->Children.empty() && S->Children[0]->Kind == NodeKind::Import)
                Program.DeclareBinding(S->Name, BindingKind::Import);
            else {
                const auto& Type = Globals.at(S->Name);
                Program.DeclareBinding(S->Name, BindingKind::Var,
                    Program.AddType(Type.starts_with("#") || Type.starts_with("&") ? "dynamic" : Type));
            }
        }
        for (auto& F : Ast.Functions) AnalyzeNamed(F);
        for (auto& C : Ast.Classes) {
            if (C.Interface || !C.Alias.empty()) continue;
            Parameters = C.TypeParameters;
            CurrentClass = &C;
            auto Self = C.At.Text;
            if (!Parameters.empty()) {
                Self += "<";
                for (auto& P : Parameters) Self += P + ",";
                Self.back() = '>';
            }
            for (auto& M : C.Methods) {
                if (C.NativeModule) continue;
                Scopes.emplace_back();
                if (!M.Static) Scopes.back()["this"] = Self;
                if (M.Name == "#ctor" && !C.Parent.empty()) {
                    auto& Statements = M.Body->Children;
                    Node* First = Statements.empty() || Statements.front()->Kind != NodeKind::Expression ?
                        nullptr : Statements.front()->Children.front().get();
                    if (First && First->Kind == NodeKind::Call && First->Children[0]->Kind == NodeKind::Name &&
                        First->Children[0]->Name == "super") BaseInitializer = First;
                    else if (View(C.Parent).Methods.contains("#ctor")) {
                        const auto& Parent = *View(C.Parent).Methods.at("#ctor").Ast;
                        if (!Parent.Defaults.empty() && !Parent.Defaults.front())
                            Fail(M.At, "constructor must begin with super(...) to pass required base arguments");
                        auto S = Make(NodeKind::Expression, M.At);
                        auto Call = Make(NodeKind::Call, M.At);
                        auto Target = Make(NodeKind::Name, M.At); Target->Name = "super";
                        Call->Children.push_back(std::move(Target));
                        BaseInitializer = Call.get();
                        S->Children.push_back(std::move(Call));
                        Statements.insert(Statements.begin(), std::move(S));
                    }
                }
                if (M.Name == "#ctor" && !C.FieldInitializers.empty()) {
                    auto& Statements = M.Body->Children;
                    Statements.insert(Statements.begin() + (BaseInitializer ? 1 : 0),
                        std::make_move_iterator(C.FieldInitializers.begin()), std::make_move_iterator(C.FieldInitializers.end()));
                }
                if (AnalyzedFunctions.insert(&M).second) Body(M);
                BaseInitializer = nullptr;
                Scopes.pop_back();
            }
        }
        Parameters.clear();
        CheckFieldCycles();
        for (auto& [Base, Override] : Overrides) {
            ResolveMethodResult(Base);
            if (!SameSignature(*Base.Ast, *Override)) Fail(Override->At, "override signature mismatch");
        }
        // Consumers compiling against this image need complete schemas for types in its API.
        for (const auto& C : Ast.Classes) if (C.Alias.empty()) {
            if (std::ranges::find(Ast.Exports, C.At.Text.substr(0, C.At.Text.find('.'))) != Ast.Exports.end())
                Retain(C.At.Text, true);
            for (const auto& Base : Types.at(C.At.Text).Supertypes) Retain(Base, true);
        }
        for (const auto& Name : Ast.Exports) {
            if (auto F = Functions.find(Name); F != Functions.end()) RetainSignature(*F->second, true);
            if (auto V = Globals.find(Name); V != Globals.end()) Retain(V->second, true);
        }
        for (size_t I = 0; I < ApiTypes.size(); ++I) {
            auto& T = *ApiTypes[I];
            Build(T);
            for (const auto& P : T.Supertypes) Retain(P, true);
            for (const auto& [_, F] : T.Fields) Retain(F, true);
            for (const auto& [Name, M] : T.Methods) {
                UseMethod(T, Name);
                RetainSignature(*M.Ast, true);
            }
        }
        // The worklist grows as retained declarations expose additional signature dependencies.
        for (size_t I = 0; I < Program.Classes.size(); ++I) {
            auto& T = Types.at(Program.Classes[I].Name);
            Build(T);
            // The VM can request any member contract of an applied native type by name.
            if (T.Ast->NativeModule && T.Erased)
                for (const auto& [Name, M] : T.Methods) UseMethod(T, Name);
            Retain(T.Ast->ImportedParent);
            for (const auto& P : T.Supertypes) Retain(P);
            for (const auto& [_, F] : T.Fields) Retain(F);
            for (const auto& [Name, M] : T.Methods)
                if (T.Ast->Alias.empty() || UsedMethods.contains({T.Ast->At.Text, Name})) RetainSignature(*M.Ast);
            for (const auto& [_, A] : T.Ast->Access) Retain(A.Owner);
        }
        for (const auto& [Name, Route] : Aliases)
            if (Types.at(Route.first).Index != UINT32_MAX) Program.ClassAliases.emplace(Name, Route);
        for (const auto& [At, E] : Ast.Enums)
            if (!E.ImportAlias.empty() && UsedEnums.contains(E.Name)) Program.Enums.push_back(E);
        for (auto& C : Ast.Classes) {
            auto& T = Types.at(C.At.Text);
            if (T.Index == UINT32_MAX) continue;
            auto& Layout = Program.Classes[T.Index];
            Layout.PartialImport = !C.Alias.empty() && !Complete.contains(C.At.Text);
            if (Layout.PartialImport) {
                // Preserve the full virtual slot order even for methods never called here.
                std::erase_if(Layout.DeclaredMethods, [&](const auto& D) {
                    return C.NativeModule || D.Name == "#ctor" || T.Methods.at(D.Name).Ast->Static ||
                        (Layout.Access.contains(D.Name) && Layout.Access.at(D.Name).Level == Visibility::Private);
                });
            }
            auto& Schema = *Layout.Signature;
            Schema.Parameters = C.TypeParameters;
            Schema.Supertypes = T.Supertypes;
            for (auto& [Name, Field] : T.Fields) {
                Schema.Fields[Name] = Field;
                Layout.MemberContracts.emplace(Name, Program.AddType(Field, C.At.Text));
            }
            for (auto& F : Layout.Fields) F.Contract = Layout.MemberContracts.at(F.Name);
            for (auto& Base : T.Supertypes) Layout.BaseContracts.push_back(Program.AddType(Base, C.At.Text));
            for (auto& [Name, M] : T.Methods) {
                if (Layout.PartialImport && !UsedMethods.contains({C.At.Text, Name})) continue;
                ResolveMethodResult(M);
                auto& Sig = Schema.Methods[Name];
                Sig = {M.Ast->ParameterTypes, M.Ast->ReturnType, M.Ast->RestType};
                if (C.NativeModule || C.Interface) {
                    Sig.Static = M.Ast->Static;
                    Sig.Defaults = M.Ast->Defaults;
                    for (size_t I = 0; I < Sig.Parameters.size(); ++I)
                        if (M.Ast->ReferenceParameters.contains(M.Ast->Parameters[I]))
                            Sig.Parameters[I] = "byref " + Sig.Parameters[I];
                }
                Layout.MemberContracts.emplace(Name, DeclarationType(Program, *M.Ast, C.At.Text));
            }
        }
        for (auto& W : Wrappers) W.Body.ReturnType = W.Method->ReturnType;
        for (auto& C : Ast.Classes) {
            if (C.Interface || C.NativeModule || Types.at(C.At.Text).Index == UINT32_MAX) continue;
            for (auto& M : C.Methods) {
                auto Id = Types.at(C.At.Text).Methods.at(M.Name).Body;
                if (Id == UINT32_MAX) continue;
                if (!M.Static) {
                    M.Parameters.insert(M.Parameters.begin(), "this"); M.ParameterTypes.insert(M.ParameterTypes.begin(), C.At.Text);
                    M.Defaults.insert(M.Defaults.begin(), std::nullopt);
                }
                auto& Body = Program.Constants[Id].EditFunction();
                Body.DeclaredType = DeclarationType(Program, M, C.At.Text);
                if (!M.RestType.empty()) Body.DeclaredRest = Program.AddType(M.RestType, C.At.Text);
                EraseSignature(M, C.TypeParameters);
                M.Name = C.At.Text + "." + M.Name;
                if (C.Alias.empty()) {
                    if (!C.TypeParameters.empty()) Emission.Templates.emplace(Id, &M);
                    Emitter::CompileFunction(Program, Emission, M, Body);
                } else Emitter::SetSignature(M, Body);
            }
        }
        for (auto& [Id, Wrapper, Method, Dispatch] : Wrappers) {
            auto Owner = Wrapper.ParameterTypes.front();
            auto& T = Types.at(Owner);
            auto& C = *T.Ast;
            if (FixedDispatch(T, Dispatch->Name))
                Dispatch->DirectTarget = static_cast<std::uint16_t>(T.Methods.at(Dispatch->Name).Body);
            auto& Body = Program.Constants[Id].EditFunction();
            Body.DeclaredType = DeclarationType(Program, Wrapper, C.At.Text);
            if (!Wrapper.RestType.empty()) Body.DeclaredRest = Program.AddType(Wrapper.RestType, C.At.Text);
            EraseSignature(Wrapper, C.TypeParameters);
            Emitter::CompileFunction(Program, Emission, Wrapper, Body);
        }
    }
};
