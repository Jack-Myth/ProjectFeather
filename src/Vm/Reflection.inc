using ReflectionArgs = const std::vector<Value>&;

class ReflectionFunction final : public NativeObject {
public:
    ReflectionFunction(NativeObjectType& Type, unsigned Min, unsigned Max, std::function<Value(ReflectionArgs)> Body, NativeCallMode Mode)
        : NativeObject(Type, Mode), MinArity(Min), MaxArity(Max), Body(std::move(Body)) {}
    ObjectType GetObjectType() const override {
        return ObjectType::Host;
    }

    bool IsCallable() const override {
        return true;
    }

    Value Call(ReflectionArgs Args) override {
        if (Args.size() < MinArity || Args.size() > MaxArity) {
            return Value::Error("wrong reflection argument count");
        }
        return Body(Args);
    }

private:
    unsigned MinArity, MaxArity;
    std::function<Value(ReflectionArgs)> Body;
};

class ReflectionRecord : public NativeObject {
public:
    explicit ReflectionRecord(NativeObjectType& Type, std::string_view StaticType = {})
        : NativeObject(Type), StaticType(StaticType) {}
    std::string_view StaticType;
    ObjectType GetObjectType() const override {
        return ObjectType::Host;
    }

    Value GetMember(const Value& Key) override {
        if (Key.GetType() == ValueType::String) {
            if (auto* Member = FindDataMember(Key.AsString())) return *Member;
            if (auto It = Properties.find(Key.AsString()); It != Properties.end()) {
                return It->second();
            }
        }
        return Value::Error("unknown reflection member");
    }

    const Value* FindDataMember(const std::string& Key) const noexcept override {
        auto It = Members.find(Key);
        return It == Members.end() ? nullptr : &It->second;
    }
    void Method(std::string Name, unsigned Arity, std::function<Value(ReflectionArgs)> Body,
                NativeCallMode Mode = NativeCallMode::Framed) {
        Method(std::move(Name), Arity, Arity, std::move(Body), Mode);
    }
    void Method(std::string Name, unsigned Min, unsigned Max, std::function<Value(ReflectionArgs)> Body,
                NativeCallMode Mode = NativeCallMode::Framed) {
        Members.emplace(std::move(Name), Value::FromObject(std::make_shared<ReflectionFunction>(
                                             *GetNativeObjectType(), Min, Max, std::move(Body), Mode)));
    }
    std::map<std::string, Value> Members;
    std::map<std::string, std::function<Value()>> Properties;
};

class ReflectedType final : public ReflectionRecord {
public:
    explicit ReflectedType(NativeObjectType& Type) : ReflectionRecord(Type, "descriptor:Descriptor") {}
    std::string Name, Kind;
    std::shared_ptr<const Module> Owner;
    std::uint32_t Index = 0;
    NativeClassBase* Native = nullptr;
    using Entries = std::vector<std::pair<std::string, Value>>;
    std::map<std::string, Entries> Metadata;
};

class TypeModule final : public ReflectionRecord {
public:
    explicit TypeModule(NativeObjectType& Type) : ReflectionRecord(Type), Machine(Type.GetVm()) {
        for (auto [Key, Name] : ReflectionTypes::Builtins) {
            Properties.emplace(Key, [this, Key, Name] {
                return Members.emplace(Key, Builtin(Name)).first->second;
            });
        }
        Method("Of", 1, [this](ReflectionArgs A) { return Of(A[0]); });
        Method("From", 1, [this](ReflectionArgs A) { return From(A[0]); });
        Method("Is", 2, [this](ReflectionArgs A) {
            auto T = From(A[1]);
            return T.IsError() ? T : Value::Bool(Matches(A[0], Descriptor(T)));
        });
    }

private:
    Vm& Machine;
    // Each VM owns one TypeModule. Repeated lookups share descriptor identity within that VM.
    std::map<std::string, Value> Builtins;
    std::map<std::tuple<const Module*, bool, std::uint32_t>, Value> ScriptTypes;
    std::map<NativeClassBase*, Value> NativeTypes;

    static ReflectedType& Descriptor(const Value& V) {
        return *static_cast<ReflectedType*>(V.AsNativeObject().get());
    }

    Value Array(const std::vector<Value>& Values, std::string_view Element) {
        // Copy the container so callers can edit the array while sharing its cached records.
        Module Types;
        auto Id = Types.AddType(Element);
        auto* A = Machine.CreateArray(Machine.BindType(Types, Id));
        for (const auto& V : Values) {
            A->AppendArray(V);
        }
        return Value::FromScript(A);
    }

    static void AddParser(ReflectedType& D, std::string Name, Value Default,
                          bool TakesRadix, auto Parse) {
        for (bool ByRef : {false, true}) {
            unsigned Required = ByRef ? 2 : 1;
            D.Method(ByRef ? "Try" + Name : Name, Required, Required + TakesRadix,
                     [=](ReflectionArgs Args) {
                if (Args[0].GetType() != ValueType::String) return Value::Error("expected string to parse");
                auto* Result = ByRef ? LocalReference::Resolve(Args[1]) : nullptr;
                if (ByRef && !Result) return Value::Error("expected byref result");
                int Radix = 10;
                if (Args.size() > Required) {
                    if (!Args.back().IsNumeric()) return Value::Error("expected numeric radix");
                    double Base = Args.back().AsNumber();
                    if (Base != std::trunc(Base) || Base < 0 || Base == 1 || Base > 36)
                        return Value::Error("radix must be 0 or 2..36");
                    Radix = static_cast<int>(Base);
                }
                auto Parsed = Parse(Args[0].AsString(), Radix);
                if (Result) {
                    Result->Set(Parsed.value_or(Default));
                    return Value::Bool(Parsed.has_value());
                }
                return Parsed ? *Parsed : Value::Error("invalid or out-of-range input");
            }, ByRef ? NativeCallMode::Framed : NativeCallMode::Replayable);
        }
    }

    Value Builtin(const std::string& Name) {
        auto& Slot = Builtins[Name];
        if (Slot.GetType() == ValueType::Null) {
            std::string Kind = "primitive";
            if (Name == "Error") {
                Kind = "error";
            } else if (Name == "Function") {
                Kind = "function";
            } else if (Name == "ScriptObject" || Name == "Array") {
                Kind = "object";
            } else if (Name == "ByteBuffer" || Name == "NativeObject") {
                Kind = "native";
            }
            Slot = Make(Name, Kind, {}, 0, nullptr);
            auto& D = Descriptor(Slot);
            D.StaticType = D.Name; // Builtin slots are keyed by the runtime name.
            if (Name == "number") {
                AddParser(D, "Parse", Value::Number(0), false,
                          [](std::string_view Text, int) { return TextConversions::ParseDecimal(Text); });
                AddParser(D, "ParseInt", Value::Number(0), true,
                          [](std::string_view Text, int Radix) { return TextConversions::ParseInteger(Text, false, Radix); });
            } else if (Name == "byte") {
                AddParser(D, "Parse", Value::Byte(0), true,
                          [](std::string_view Text, int Radix) { return TextConversions::ParseInteger(Text, true, Radix); });
            } else if (Name == "bool") {
                AddParser(D, "Parse", Value::Bool(false), false,
                          [](std::string_view Text, int) { return TextConversions::ParseBool(Text); });
            } else if (Name == "string") {
                D.Method("Join", 2, [](ReflectionArgs A) { return TextConversions::Join(A[0], A[1]); }, NativeCallMode::Replayable);
                D.Method("IsEmpty", 1, [](ReflectionArgs A) {
                    if (A[0].GetType() != ValueType::String) return Value::Error("expected string");
                    return Value::Bool(A[0].AsString().empty());
                }, NativeCallMode::Replayable);
                D.Method("FromCodePoint", 1, [](ReflectionArgs A) {
                    if (!A[0].IsNumeric()) return Value::Error("expected Unicode code point");
                    double N = A[0].AsNumber();
                    if (N != std::trunc(N) || !(N >= 0 && N <= 0x10ffff) || (N >= 0xd800 && N <= 0xdfff))
                        return Value::Error("invalid Unicode scalar value");
                    std::string Text;
                    AppendUtf8(Text, static_cast<std::uint32_t>(N));
                    return Value::String(std::move(Text));
                }, NativeCallMode::Replayable);
            }
        }
        return Slot;
    }

    Value NativeType(NativeClassBase* Class) {
        auto& Slot = NativeTypes[Class];
        if (Slot.GetType() == ValueType::Null) {
            Slot = Make(Class->GetId().Name, "native", {}, 0, Class);
        }
        return Slot;
    }

    Value ScriptType(std::shared_ptr<const Module> Owner, std::uint32_t Index, bool Enum) {
        // Follow LinkedTypes / LinkedEnums to the defining module before interning the descriptor.
        for (unsigned Depth = 0; Depth < 256; ++Depth) {
            const auto& Name = Enum ? Owner->Enums[Index].Name : Owner->Classes[Index].Name;
            const auto& Links = Owner->GetTypeLinks(Enum);
            auto Link = Links.find(Name);
            if (Link == Links.end()) {
                if (!(Enum ? Owner->Enums[Index].ImportAlias : Owner->Classes[Index].ImportAlias).empty()) {
                    if (!Enum && Owner->Classes[Index].NativeModule) {
                        const auto& C = Owner->Classes[Index];
                        if (auto* N = dynamic_cast<NativeClassBase*>(
                                Machine.FindNativeObjectType({*C.NativeModule, C.DefinitionName}))) {
                            return NativeType(N);
                        }
                    }
                    return {};
                }
                auto& Slot = ScriptTypes[{Owner.get(), Enum, Index}];
                if (Slot.GetType() == ValueType::Null) {
                    const auto* Kind = Enum ? "enum" : (Owner->Classes[Index].Interface ? "interface" : "class");
                    Slot = Make(Name, Kind, Owner, Index, nullptr);
                }
                return Slot;
            }
            Index = Link->second.second;
            Owner = Link->second.first.lock();
            if (!Owner) {
                return {};
            }
        }
        return {};
    }

    Value Resolve(const std::shared_ptr<const Module>& Owner, const std::string& Name) {
        if (Owner) {
            for (unsigned I = 0; I < Owner->Classes.size(); ++I) {
                if (Owner->Classes[I].Name == Name) {
                    return ScriptType(Owner, I, false);
                }
            }
            for (unsigned I = 0; I < Owner->Enums.size(); ++I) {
                if (Owner->Enums[I].Name == Name) {
                    return ScriptType(Owner, I, true);
                }
            }
        }
        if (Name.starts_with("(")) {
            return Builtin("Function");
        }
        for (auto B : ReflectionTypes::Builtins) {
            if (B.Name == Name) {
                return Builtin(Name);
            }
        }
        return {};
    }

    Value From(const Value& V) {
        if (V.GetType() == ValueType::Object && V.GetObjectType() == ObjectType::Host) {
            auto* N = V.AsNativeObject().get();
            if (dynamic_cast<ReflectedType*>(N)) {
                return V;
            }
            if (auto* C = dynamic_cast<ScriptClassValue*>(N)) {
                return ScriptType(C->GetOwner(), C->GetIndex(), false);
            }
            if (auto* E = dynamic_cast<EnumNamespace*>(N)) {
                return ScriptType(E->Owner, E->Index, true);
            }
            if (auto* C = N->GetRepresentedClass()) {
                return NativeType(C);
            }
        }
        return Value::Error("expected a type, class, interface or enum namespace");
    }

    Value Of(const Value& V) {
        switch (V.GetType()) {
        case ValueType::Null:
            return Builtin("null");
        case ValueType::Bool:
            return Builtin("bool");
        case ValueType::Number:
            return Builtin("number");
        case ValueType::Byte:
            return Builtin("byte");
        case ValueType::String:
            return Builtin("string");
        case ValueType::Object:
            break;
        }
        switch (V.GetObjectType()) {
        case ObjectType::Script: {
            auto* S = V.AsScriptObject();
            if (S->GetClassModule()) {
                return ScriptType(S->GetClassOwner(), S->GetClassIndex(), false);
            }
            return Builtin(S->IsArray() ? "Array" : "ScriptObject");
        }
        case ObjectType::Error:
            return Builtin("Error");
        case ObjectType::Function:
            return Builtin("Function");
        case ObjectType::Host:
            if (ByteBufferData(V)) {
                return Builtin("ByteBuffer");
            }
            if (auto* C = V.AsNativeObject()->GetInstanceClass()) {
                return NativeType(C);
            }
            return Builtin("NativeObject");
        }
        return Value::Error("unknown value type");
    }

    bool Assignable(ReflectedType& Source, ReflectedType& Target) {
        if (&Source == &Target) {
            return true;
        }
        if (Source.Native && Target.Native) {
            return Source.Native->IsA(Target.Native->GetId());
        }
        if (Source.Owner && Source.Kind != "enum") {
            for (const auto& N : Source.Owner->Classes[Source.Index].Supertypes) {
                auto T = Resolve(Source.Owner, N);
                if (T.GetType() != ValueType::Null && &Descriptor(T) == &Target) {
                    return true;
                }
            }
        }
        return false;
    }

    bool Matches(const Value& V, ReflectedType& T) {
        if (V.GetType() == ValueType::Null) {
            return &T == &Descriptor(Builtin("null"));
        }
        if (T.Owner) {
            return T.Owner->Accepts(T.Name, V);
        }
        return Assignable(Descriptor(Of(V)), T);
    }

    Value Make(const std::string& Name, const std::string& Kind, std::shared_ptr<const Module> Owner,
               unsigned Index, NativeClassBase* Native) {
        auto D = std::make_shared<ReflectedType>(*GetNativeObjectType());
        auto& T = *D;
        T.Name = Name;
        T.Kind = Kind;
        T.Owner = std::move(Owner);
        T.Index = Index;
        T.Native = Native;
        T.Members = {{"Name", Value::String(Name)},
                     {"Kind", Value::String(Kind)},
                     {"IsClass", Value::Bool(Kind == "class" || Native)},
                     {"IsInterface", Value::Bool(Kind == "interface")},
                     {"IsEnum", Value::Bool(Kind == "enum")},
                     {"IsNative", Value::Bool(Kind == "native")},
                     {"IsPrimitive", Value::Bool(Kind == "primitive")}};
        T.Properties["Base"] = [this, &T]() -> Value {
            if (T.Native && T.Native->GetParent()) {
                return NativeType(T.Native->GetParent());
            }
            if (T.Kind == "class") {
                const auto& Supers = T.Owner->Classes[T.Index].Supertypes;
                for (auto I = Supers.rbegin(); I != Supers.rend(); ++I) {
                    auto Super = Resolve(T.Owner, *I);
                    if (Super.GetType() != ValueType::Null && Descriptor(Super).Kind == "class") {
                        return Super;
                    }
                }
            }
            return {};
        };
        T.Method("IsAssignableTo", 1, [this, &T](ReflectionArgs A) {
            auto Other = From(A[0]);
            return Other.IsError() ? Other : Value::Bool(Assignable(T, Descriptor(Other)));
        });
        T.Method("GetInterfaces", 0, [this, &T](ReflectionArgs) {
            std::vector<Value> List;
            if (T.Kind == "class" || T.Kind == "interface") {
                for (const auto& N : T.Owner->Classes[T.Index].Supertypes) {
                    auto Super = Resolve(T.Owner, N);
                    if (Super.GetType() != ValueType::Null && Descriptor(Super).Kind == "interface") {
                        List.push_back(Super);
                    }
                }
            }
            return Array(List, "descriptor:Descriptor");
        });
        T.Method("CreateInstance", 0, [this, &T](ReflectionArgs) {
            if (T.Kind != "class") {
                return Value::Error("expected constructible script class");
            }
            return ConstructClass(Machine, T.Owner, T.Index, {});
        });
        for (std::string Category : {"Fields", "Methods", "StaticMethods", "EnumEntries"}) {
            T.Method("Get" + Category, 0, [this, &T, Category](ReflectionArgs) {
                std::vector<Value> List;
                for (auto& [_, Info] : Metadata(T, Category)) {
                    List.push_back(Info);
                }
                return Array(List, Category == "Fields" ? "reflection:Field" :
                                   Category == "EnumEntries" ? "reflection:EnumEntry" : "reflection:Method");
            });
        }
        for (std::string Item : {"Field", "Method"}) {
            T.Method("Get" + Item, 1, [this, &T, Item](ReflectionArgs A) -> Value {
                if (A[0].GetType() != ValueType::String) {
                    return Value::Error("expected member name");
                }
                for (auto& [N, Info] : Metadata(T, Item + "s")) {
                    if (N == A[0].AsString()) {
                        return Info;
                    }
                }
                return {};
            });
        }
        for (bool ByName : {false, true}) {
            T.Method(ByName ? "GetEnumValue" : "GetEnumName", 1, [&T, ByName](ReflectionArgs A) -> Value {
                if (T.Kind == "enum") {
                    for (const auto& E : T.Owner->Enums[T.Index].Entries) {
                        if (ByName && A[0].GetType() == ValueType::String && A[0].AsString() == E.Name) {
                            return Value::Number(E.Value);
                        }
                        if (!ByName && A[0].GetType() == ValueType::Number && A[0].AsNumber() == E.Value) {
                            return Value::String(E.Name);
                        }
                    }
                }
                return {};
            });
        }
        return Value::FromObject(D);
    }

    Value Field(ReflectedType& T, const std::string& Name, const std::string& Type,
                const NativeValueType* Native) {
        auto F = std::make_shared<ReflectionRecord>(*GetNativeObjectType(), "reflection:Field");
        F->Members = {{"Name", Value::String(Name)}, {"TypeName", Value::String(Type)}};
        F->Properties["Type"] = [this, &T, Type, Native] {
            if (Native && Native->Class) {
                auto* Type = Machine.FindNativeObjectType(*Native->Class);
                if (auto* C = dynamic_cast<NativeClassBase*>(Type)) return NativeType(C);
                if (auto* E = dynamic_cast<NativeEnumType*>(Type)) return ScriptType(E->Owner, 0, true);
            }
            return Resolve(T.Owner, Type);
        };
        for (bool Write : {false, true}) {
            F->Method(Write ? "Set" : "Get", Write ? 2 : 1,
                      [this, &T, Name, Type, Native, Write](ReflectionArgs A) {
                if (A[0].GetType() == ValueType::Null || !Matches(A[0], T)) {
                    return Value::Error("invalid field receiver");
                }
                auto Key = Value::String(Name);
                if (Write && Native && !Native->Accepts(A[1], Machine)) {
                    return Value::Error("expected " + Type);
                }
                if (Native) {
                    return Write ? A[0].AsNativeObject()->SetMember(Key, A[1])
                                 : A[0].AsNativeObject()->GetMember(Key);
                }
                auto* S = A[0].AsScriptObject();
                return Write ? S->SetRaw(Key, A[1]) : S->GetRaw(Key).value_or(Value{});
            });
        }
        return Value::FromObject(F);
    }

    Value MethodInfo(ReflectedType& T, const std::string& Name, bool Static, std::vector<std::string> Params,
                     const std::string& Result, unsigned Index) {
        auto M = std::make_shared<ReflectionRecord>(*GetNativeObjectType(), "reflection:Method");
        M->Members = {{"Name", Value::String(Name)},
                      {"ReturnTypeName", Value::String(Result)},
                      {"IsStatic", Value::Bool(Static)},
                      {"ParameterCount", Value::Number(static_cast<double>(Params.size()))}};
        M->Properties["ParameterTypeNames"] = [this, Params] {
            std::vector<Value> Names;
            for (const auto& P : Params) {
                Names.push_back(Value::String(P));
            }
            return Array(Names, "string");
        };
        M->Method("Invoke", 2, [this, &T, Name, Index, Static](ReflectionArgs A) {
            if (!A[1].IsScriptObject() || !A[1].AsScriptObject()->IsArray()) {
                return Value::Error("Invoke expects an argument array");
            }
            if (!Static && (A[0].GetType() == ValueType::Null || !Matches(A[0], T))) {
                return Value::Error("invalid method receiver");
            }
            auto Args = A[1].AsScriptObject()->ExportArrayElements();
            if (!Static) {
                Args.insert(Args.begin(), A[0]);
            }
            if (T.Native) {
                if (Static) {
                    return T.Native->FindStaticMethod(Name)->Call(Machine, {}, Args);
                }
                return Machine.Call(T.Native->FindMethod(Name), std::move(Args));
            }
            FunctionPrototype Signature;
            const auto& C = T.Owner->Classes[T.Index];
            const auto& F = Static ? *T.Owner->Constants[Index].Function : MethodPrototype(*T.Owner, C, Name, Signature);
            if ((Args.size() > F.ParameterCount && F.RestType.empty()) ||
                (Args.size() < F.ParameterCount && !F.Defaults[Args.size()])) {
                return Value::Error("wrong reflected method argument count");
            }
            if (!Static) return InvokeScriptMember(Machine, *T.Owner, C, Name, Args);
            return Machine.Call(Machine.GetFunctionConstant(*T.Owner, Index), std::move(Args));
        });
        return Value::FromObject(M);
    }

    const ReflectedType::Entries& Metadata(ReflectedType& T, const std::string& Category) {
        // Materialize each category on first access. Named and bulk lookups share the same records.
        if (auto It = T.Metadata.find(Category); It != T.Metadata.end()) {
            return It->second;
        }
        ReflectedType::Entries Entries;
        if (Category == "EnumEntries") {
            if (T.Kind == "enum") {
                for (const auto& E : T.Owner->Enums[T.Index].Entries) {
                    auto Info = std::make_shared<ReflectionRecord>(*GetNativeObjectType(), "reflection:EnumEntry");
                    Info->Members = {{"Name", Value::String(E.Name)}, {"Value", Value::Number(E.Value)}};
                    Entries.emplace_back(E.Name, Value::FromObject(Info));
                }
            }
        } else if (T.Native) {
            std::unordered_set<std::string> Seen;
            for (auto* C = T.Native; C; C = C->GetParent()) {
                if (Category == "Fields") {
                    for (const auto& [N, F] : C->GetFields()) {
                        if (Seen.insert(N).second) {
                            Entries.emplace_back(N, Field(T, N, F.Name(), &F));
                        }
                    }
                } else {
                    bool Static = Category == "StaticMethods";
                    for (const auto& [N, M] : Static ? C->GetStaticMethods() : C->GetMethods()) {
                        if (!Seen.insert(N).second) {
                            continue;
                        }
                        std::vector<std::string> Params;
                        for (const auto& P : M.GetSignature().Parameters) {
                            Params.push_back(P.Type.Name());
                        }
                        Entries.emplace_back(
                            N, MethodInfo(T, N, Static, std::move(Params), M.GetSignature().Result.Name(), 0));
                    }
                }
            }
        } else if (T.Kind == "class" || T.Kind == "interface") {
            const auto& C = T.Owner->Classes[T.Index];
            if (Category == "Fields") {
                for (const auto& F : C.Fields) {
                    Entries.emplace_back(F.Name, Field(T, F.Name, F.Type, nullptr));
                }
            } else {
                bool Static = Category == "StaticMethods";
                auto AddMethod = [&](const std::string& N, unsigned I) {
                    FunctionPrototype Signature;
                    const auto& F = Static ? *T.Owner->Constants[I].Function : MethodPrototype(*T.Owner, C, N, Signature);
                    auto Params = F.ParameterTypes;
                    Params.resize(F.ParameterCount);
                    if (!Static && !Params.empty()) {
                        Params.erase(Params.begin());
                    }
                    Entries.emplace_back(N, MethodInfo(T, N, Static, std::move(Params), F.ReturnType, I));
                };
                if (!Static && C.Interface && C.Signature) {
                    for (const auto& [N, Sig] : C.Signature->Methods) AddMethod(N, 0);
                } else for (const auto& [N, I] : Static ? C.StaticMethods : C.Methods) AddMethod(N, I);
            }
        }
        return T.Metadata.emplace(Category, std::move(Entries)).first->second;
    }
};
