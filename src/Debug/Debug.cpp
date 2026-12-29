// 实现 VM 调试目标（DebugTarget）：负责内部 JSON-RPC 调试协议分发、断点/条件断点管理、
// 单步控制（Into/Over/Out）、暂停等待循环，以及栈帧/变量检查与即时表达式求值。
#include "../Identifier.hpp"
#include "../Vm/LocalReference.hpp"
#include <Feather/Debug.h>
#include <Feather/Program.h>
#if FEATHER_ENABLE_COMPILER
#include <Feather/Compiler.h>
#endif

#include <Feather/Protocol/Json.h>

#include <algorithm>
#include <cctype>
#include <charconv>
#include <cmath>
#include <condition_variable>
#include <cstdint>
#include <deque>
#include <mutex>
#include <optional>
#include <stdexcept>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

namespace Feather
{
namespace
{

using Protocol::Find;
using Protocol::Integer;
using Protocol::Json;

std::string Encode(const Json& Input)
{
    return Protocol::EncodeJson(Input);
}

const Json::Object& Parameters(const Json::Object& Request)
{
    auto Input = Find(Request, "params");
    if (!Input)
    {
        static const Json::Object Empty;
        return Empty;
    }
    if (!Input->IsObject())
        throw std::invalid_argument("params must be an object");
    return Input->Members();
}

std::string NumberDescription(double Input)
{
    if (std::isnan(Input))
        return "NaN";
    if (std::isinf(Input))
        return Input < 0 ? "-Infinity" : "Infinity";
    char Buffer[64];
    auto Result = std::to_chars(Buffer, Buffer + sizeof(Buffer), Input, std::chars_format::general);
    if (Result.ec != std::errc{})
        return "number";
    return std::string(Buffer, Result.ptr);
}

bool IsDebugParameterName(std::string_view Name)
{
    if (!IsIdentifier(Name))
        return false;
    static const std::unordered_set<std::string_view> Keywords{
        "class",  "interface", "this",     "dynamic", "extend",   "implement", "super", "public", "protected",
        "private","static",    "override", "as",      "typedef",  "enum",      "is",    "declare","byref",
        "def",    "var",       "import",   "export",  "return",   "try",       "catch", "finally","throw",
        "if",     "else",      "while",    "for",     "select",   "out",       "case",  "default","break",
        "continue","null",     "true",     "false",   "object",   "byte"};
    return !Keywords.contains(Name);
}

std::string RewriteThisIdentifier(std::string_view Expression, std::string_view Replacement)
{
    std::string Output;
    Output.reserve(Expression.size());
    bool AfterDot = false;
    for (std::size_t I = 0; I < Expression.size();)
    {
        char C = Expression[I];
        if (C == '"' || C == '\'')
        {
            char Quote = C;
            Output.push_back(Expression[I++]);
            while (I < Expression.size())
            {
                char Ch = Expression[I++];
                Output.push_back(Ch);
                if (Ch == '\\' && I < Expression.size())
                    Output.push_back(Expression[I++]);
                else if (Ch == Quote)
                    break;
            }
            AfterDot = false;
            continue;
        }
        if (IsIdentifierStart(C))
        {
            std::size_t Start = I++;
            while (I < Expression.size() && IsIdentifierPart(Expression[I]))
                ++I;
            auto Token = Expression.substr(Start, I - Start);
            if (!AfterDot && Token == "this")
                Output.append(Replacement);
            else
                Output.append(Token);
            AfterDot = false;
            continue;
        }
        Output.push_back(C);
        if (C == '.')
            AfterDot = true;
        else if (!std::isspace(static_cast<unsigned char>(C)))
            AfterDot = false;
        ++I;
    }
    return Output;
}

} // namespace

// DebugTarget 核心状态机：由互斥锁与条件变量协调协议线程与 VM 执行线程之间的暂停、唤醒与命令投递。
struct DebugTarget::Impl final
{
    enum class Step
    {
        None,
        Into,
        Over,
        Out
    };

    struct LocationKey
    {
        std::string ModuleId;
        std::uint32_t FunctionId = 0;
        std::size_t Pc = 0;
        bool operator==(const LocationKey&) const = default;
    };

    // 缓存已编译的调试表达式/条件断点计划，以及对应栈帧中按顺序绑定的局部变量槽位。
    struct ExpressionPlan
    {
        CompiledProgram Compiled;
        std::vector<std::uint32_t> LocalSlots;
        std::string Source;
        std::unordered_map<std::string, std::string> Globals;
    };

    struct Breakpoint
    {
        std::uint64_t Id = 0;
        std::string ModuleId;
        std::size_t Line = 0;
        std::optional<std::size_t> Column;
        std::string Condition;
        std::optional<LocationKey> Resolved;
        std::shared_ptr<ExpressionPlan> ConditionPlan;
    };

    struct PendingCommand
    {
        std::uint64_t Id = 0;
        std::string Method;
        Json::Object Params;
    };

    Impl(std::shared_ptr<DebugChannel> Input, DebugTargetOptions Options)
        : Channel(std::move(Input)), MaxMessageBytes(Options.MaxMessageBytes),
          WaitingForDebugger(Options.WaitForDebugger), ReportEachExecution(Options.ReportEachExecution)
    {
        if (!Channel)
            throw std::invalid_argument("null debug channel");
        if (MaxMessageBytes == 0)
            throw std::invalid_argument("debug message limit must be positive");
    }

    void Send(const Json& Message) noexcept
    {
        try
        {
            auto Text = Encode(Message);
            Channel->SendProtocolMessage(Text);
        }
        catch (...)
        {
        }
    }

    void Result(std::uint64_t Id, Json::Object Value = {}) noexcept
    {
        Send(Json::Object{{"id", Json(Id)}, {"result", Json(std::move(Value))}});
    }

    void Error(std::optional<std::uint64_t> Id, std::string Code, std::string Message) noexcept
    {
        if (!Id)
        {
            Notify("Debugger.protocolError", {{"code", Json(std::move(Code))}, {"message", Json(std::move(Message))}});
            return;
        }
        Send(Json::Object{
            {"error", Json::Object{{"code", Json(std::move(Code))}, {"message", Json(std::move(Message))}}},
            {"id", Json(*Id)}});
    }

    void Notify(std::string Method, Json::Object Params = {}) noexcept
    {
        Send(Json::Object{{"method", Json(std::move(Method))}, {"params", Json(std::move(Params))}});
    }

    static Json::Object SourceFields(const DebugFrameView& Frame)
    {
        auto FunctionName = Frame.FunctionName.empty() ? "<function #" + std::to_string(Frame.FunctionId) + ">"
                                                       : std::string(Frame.FunctionName);
        Json::Object Result{{"frameId", Json(static_cast<std::uint64_t>(Frame.FrameId))},
                            {"functionId", Json(static_cast<std::uint64_t>(Frame.FunctionId))},
                            {"functionName", Json(std::move(FunctionName))},
                            {"pc", Json(static_cast<std::uint64_t>(Frame.Pc))}};
        if (Frame.Source)
        {
            Result.emplace("byteOffset", Json(static_cast<std::uint64_t>(Frame.Source->ByteOffset)));
            Result.emplace("column", Json(static_cast<std::uint64_t>(Frame.Source->Column)));
            Result.emplace("line", Json(static_cast<std::uint64_t>(Frame.Source->Line)));
            Result.emplace("moduleId", Json(Frame.Source->ModuleId));
        }
        return Result;
    }

    static LocationKey Key(const DebugFrameView& Frame)
    {
        return {Frame.Source ? Frame.Source->ModuleId : std::string{}, Frame.FunctionId, Frame.Pc};
    }

    // 将运行时 Value 编码为调试协议摘要；对象会登记到当前 stop 周期的 Objects 表以分配 objectId 供属性展开。
    Json::Object ValueSummary(const Value& Input)
    {
        Json::Object Result;
        switch (Input.GetType())
        {
        case ValueType::Null:
            Result = {{"description", Json("null")}, {"type", Json("null")}};
            break;
        case ValueType::Bool:
            Result = {{"description", Json(Input.AsBool() ? "true" : "false")},
                      {"type", Json("bool")},
                      {"value", Json(Input.AsBool())}};
            break;
        case ValueType::Byte:
            Result = {{"description", Json(std::to_string(Input.AsByte()))},
                      {"type", Json("byte")},
                      {"value", Json(Input.AsNumber())}};
            break;
        case ValueType::Number:
            Result = {{"description", Json(NumberDescription(Input.AsNumber()))}, {"type", Json("number")}};
            if (std::isfinite(Input.AsNumber()))
                Result.emplace("value", Json(Input.AsNumber()));
            break;
        case ValueType::String:
            Result = {
                {"description", Json(Input.AsString())}, {"type", Json("string")}, {"value", Json(Input.AsString())}};
            break;
        case ValueType::Object:
        {
            auto* Identity = Input.AsObject();
            auto Found = ObjectIds.find(Identity);
            std::uint64_t Id;
            if (Found == ObjectIds.end())
            {
                Id = Objects.size() + 1;
                ObjectIds.emplace(Identity, Id);
                Objects.push_back(Input);
            }
            else
                Id = Found->second;
            std::string Description;
            switch (Input.GetObjectType())
            {
            case ObjectType::Script:
                Description = "ScriptObject";
                break;
            case ObjectType::Function:
                Description = "Function";
                break;
            case ObjectType::Error:
            {
                auto* Error = dynamic_cast<ErrorObject*>(Identity);
                Description = Error ? "Error: " + Error->GetMessage() : "Error";
                break;
            }
            case ObjectType::Host:
                Description = "HostObject";
                break;
            }
            Result = {{"description", Json(std::move(Description))}, {"objectId", Json(Id)}, {"type", Json("object")}};
            break;
        }
        }
        return Result;
    }

    static std::string PropertyName(const Value& Key)
    {
        if (Key.GetType() == ValueType::String)
            return Key.AsString();
        if (Key.GetType() == ValueType::Number)
            return NumberDescription(Key.AsNumber());
        return "<invalid key>";
    }

    static std::string_view ExpressionType(const Value& Input)
    {
        switch (Input.GetType())
        {
        case ValueType::Number:
            return "number";
        case ValueType::Byte:
            return "byte";
        case ValueType::String:
            return "string";
        case ValueType::Bool:
            return "bool";
        default:
            return "dynamic";
        }
    }

    // 将调试表达式包装为合成函数 __debug_expression 并编译：按当前 Pc
    // 收集可见局部变量（逆序去重以处理遮蔽）和引用到的全局变量。
    std::shared_ptr<ExpressionPlan> CompileExpressionPlan(const VmDebugContext& Context, std::size_t FrameId,
                                                          std::string_view Expression,
                                                          const std::shared_ptr<ExpressionPlan>& Cached = {})
    {
#if FEATHER_ENABLE_COMPILER
        if (Expression.empty())
            throw std::invalid_argument("expression must not be empty");
        auto Frame = Context.GetFrame(FrameId);
        auto Plan = std::make_shared<ExpressionPlan>();
        std::vector<std::string> Names;
        std::unordered_set<std::string> SeenNames;
        std::optional<std::uint32_t> ThisSlot;
        for (auto It = Frame.LocalVariables.rbegin(); It != Frame.LocalVariables.rend(); ++It)
        {
            if (Frame.Pc < It->StartPc || Frame.Pc >= It->EndPc)
                continue;
            if (!SeenNames.insert(It->Name).second)
                continue;
            if (It->Name == "this")
            {
                ThisSlot = It->Slot;
                continue;
            }
            if (!IsDebugParameterName(It->Name))
                continue;
            Names.push_back(It->Name);
            Plan->LocalSlots.push_back(It->Slot);
        }
        std::reverse(Names.begin(), Names.end());
        std::reverse(Plan->LocalSlots.begin(), Plan->LocalSlots.end());
        std::string EffectiveExpression(Expression);
        if (ThisSlot)
        {
            std::string ThisParam = "__debug_this";
            while (SeenNames.contains(ThisParam))
                ThisParam.push_back('_');
            SeenNames.insert(ThisParam);
            EffectiveExpression = RewriteThisIdentifier(Expression, ThisParam);
            Names.push_back(std::move(ThisParam));
            Plan->LocalSlots.push_back(*ThisSlot);
        }
        std::string Source = "def __debug_expression(";
        for (std::size_t I = 0; I < Names.size(); ++I)
        {
            if (I)
                Source += ',';
            Source += Names[I] + ":";
            Source += ExpressionType(LocalReference::Read(Frame.Locals[Plan->LocalSlots[I]]));
        }
        Source += "): dynamic { return (";
        Source += EffectiveExpression;
        Source += "); }";
        GlobalDeclarations Globals;
        for (const auto& [Name, Data] : Context.GetGlobals(FrameId))
        {
            if (EffectiveExpression.find(Name) == std::string_view::npos || SeenNames.contains(Name) ||
                !IsDebugParameterName(Name) || Name == "ByteBuffer" || Name == "array")
                continue;
            Globals[Name] = ExpressionType(Data);
        }
        if (Cached && Cached->Source == Source && Cached->Globals == Globals && Cached->LocalSlots == Plan->LocalSlots)
            return Cached;
        Plan->Source = std::move(Source);
        Plan->Globals = std::move(Globals);
        Plan->Compiled = Compile(Plan->Source, {}, Plan->Globals);
        return Plan;
#else
        throw std::runtime_error("debug expression evaluation requires compiler support");
#endif
    }

    Value EvaluateExpression(const VmDebugContext& Context, std::size_t FrameId,
                             const std::shared_ptr<ExpressionPlan>& Plan)
    {
        auto Frame = Context.GetFrame(FrameId);
        std::vector<Value> Arguments;
        Arguments.reserve(Plan->LocalSlots.size());
        for (auto Slot : Plan->LocalSlots)
        {
            if (Slot >= Frame.Locals.size())
                throw std::logic_error("debug local slot is invalid");
            Arguments.push_back(LocalReference::Read(Frame.Locals[Slot]));
        }
        return Context.Evaluate(FrameId, Plan->Compiled.Program, Plan->Compiled.Functions.at("__debug_expression"),
                                Arguments);
    }

    Json::Object Evaluate(const VmDebugContext& Context, const Json::Object& Params)
    {
        auto FrameValue = Find(Params, "frameId");
        auto ExpressionValue = Find(Params, "expression");
        if (!FrameValue || !ExpressionValue || !ExpressionValue->IsString())
            throw std::invalid_argument("frameId and expression are required");
        auto FrameId = static_cast<std::size_t>(Integer(*FrameValue, "frameId"));
        auto Plan = CompileExpressionPlan(Context, FrameId, ExpressionValue->String());
        auto Summary = ValueSummary(EvaluateExpression(Context, FrameId, Plan));
        Summary.emplace("stopId", Json(StopId));
        return Summary;
    }

    Json::Object SetVariable(const VmDebugContext& Context, const Json::Object& Params)
    {
        auto ExpressionValue = Find(Params, "expression");
        auto NameValue = Find(Params, "name");
        if (!ExpressionValue || !ExpressionValue->IsString() || !NameValue || !NameValue->IsString() ||
            NameValue->String().empty())
            throw std::invalid_argument("name and expression are required");
        auto ObjectValue = Find(Params, "objectId");
        std::size_t FrameId = 0;
        if (auto FrameValue = Find(Params, "frameId"))
            FrameId = static_cast<std::size_t>(Integer(*FrameValue, "frameId"));
        else if (!ObjectValue)
            throw std::invalid_argument("frameId or objectId is required");
        auto Plan = CompileExpressionPlan(Context, FrameId, ExpressionValue->String());
        auto Input = EvaluateExpression(Context, FrameId, Plan);

        Value Written = Input;
        if (ObjectValue)
        {
            auto Id = Integer(*ObjectValue, "objectId");
            if (Id == 0 || Id > Objects.size())
                throw std::invalid_argument("objectId is not valid for this stop");
            auto Target = Objects[static_cast<std::size_t>(Id - 1)];
            auto Properties = Context.GetProperties(Target);
            const DebugProperty* Match = nullptr;
            for (const auto& Property : Properties)
            {
                if (PropertyName(Property.Key) != NameValue->String())
                    continue;
                if (Match)
                    throw std::invalid_argument("property name is ambiguous");
                Match = &Property;
            }
            if (!Match)
                throw std::invalid_argument("property was not found");
            Written = Context.SetProperty(Target, Match->Key, std::move(Input));
        }
        else
        {
            auto ScopeValue = Find(Params, "scope");
            if (!ScopeValue || !ScopeValue->IsString())
                throw std::invalid_argument("scope is required");
            auto Frame = Context.GetFrame(FrameId);
            const auto& Name = NameValue->String();
            auto ParseSlot = [&](std::size_t Limit)
            {
                if (Name.size() < 2 || Name[0] != '$')
                    throw std::invalid_argument("slot name must use $N");
                std::size_t Slot = 0;
                auto Parsed = std::from_chars(Name.data() + 1, Name.data() + Name.size(), Slot);
                if (Parsed.ec != std::errc{} || Parsed.ptr != Name.data() + Name.size() || Slot >= Limit)
                    throw std::invalid_argument("slot name is out of range");
                return Slot;
            };
            if (ScopeValue->String() == "locals")
            {
                std::optional<std::size_t> Slot;
                if (Frame.LocalVariables.empty())
                    Slot = ParseSlot(Frame.Locals.size());
                else
                    for (auto It = Frame.LocalVariables.rbegin(); It != Frame.LocalVariables.rend(); ++It)
                    {
                        if (Frame.Pc >= It->StartPc && Frame.Pc < It->EndPc && It->Name == Name)
                        {
                            Slot = It->Slot;
                            break;
                        }
                    }
                if (!Slot)
                    throw std::invalid_argument("local variable is not visible");
                Context.SetLocal(FrameId, *Slot, std::move(Input));
            }
            else if (ScopeValue->String() == "globals")
            {
                Context.SetGlobal(FrameId, Name, std::move(Input));
            }
            else
                throw std::invalid_argument("unknown variable scope");
        }
        auto Summary = ValueSummary(Written);
        Summary.emplace("stopId", Json(StopId));
        return Summary;
    }

    Json::Object StackTrace(const VmDebugContext& Context)
    {
        Json::Array Frames;
        Frames.reserve(Context.GetFrameCount());
        for (std::size_t I = 0; I < Context.GetFrameCount(); ++I)
            Frames.emplace_back(SourceFields(Context.GetFrame(I, false)));
        return {{"frames", Json(std::move(Frames))}, {"stopId", Json(StopId)}};
    }

    Json::Object Variables(const VmDebugContext& Context, const Json::Object& Params)
    {
        auto FrameValue = Find(Params, "frameId");
        auto ScopeValue = Find(Params, "scope");
        if (!FrameValue || !ScopeValue || !ScopeValue->IsString())
            throw std::invalid_argument("frameId and scope are required");
        auto FrameId = Integer(*FrameValue, "frameId");
        auto Frame = Context.GetFrame(static_cast<std::size_t>(FrameId));
        Json::Array Variables;
        if (ScopeValue->String() == "locals")
        {
            if (Frame.LocalVariables.empty())
            {
                Variables.reserve(Frame.Locals.size());
                for (std::size_t I = 0; I < Frame.Locals.size(); ++I)
                {
                    auto Summary = ValueSummary(LocalReference::Read(Frame.Locals[I]));
                    Summary.emplace("name", Json("$" + std::to_string(I)));
                    Variables.emplace_back(std::move(Summary));
                }
            }
            else
            {
                std::unordered_set<std::string> SeenNames;
                for (auto It = Frame.LocalVariables.rbegin(); It != Frame.LocalVariables.rend(); ++It)
                {
                    const auto& Variable = *It;
                    if (Frame.Pc < Variable.StartPc || Frame.Pc >= Variable.EndPc)
                        continue;
                    if (!SeenNames.insert(Variable.Name).second)
                        continue;
                    auto Summary = ValueSummary(LocalReference::Read(Frame.Locals[Variable.Slot]));
                    Summary.emplace("name", Json(Variable.Name));
                    Variables.emplace_back(std::move(Summary));
                }
                std::reverse(Variables.begin(), Variables.end());
            }
        }
        else if (ScopeValue->String() == "globals")
        {
            auto Values = Context.GetGlobals(static_cast<std::size_t>(FrameId));
            Variables.reserve(Values.size());
            for (const auto& Item : Values)
            {
                auto Summary = ValueSummary(Item.Data);
                Summary.emplace("name", Json(Item.Name));
                Variables.emplace_back(std::move(Summary));
            }
        }
        else
            throw std::invalid_argument("unknown variable scope");
        return {{"stopId", Json(StopId)}, {"variables", Json(std::move(Variables))}};
    }

    Json::Object Properties(const VmDebugContext& Context, const Json::Object& Params)
    {
        auto ObjectValue = Find(Params, "objectId");
        if (!ObjectValue)
            throw std::invalid_argument("objectId is required");
        auto Id = Integer(*ObjectValue, "objectId");
        if (Id == 0 || Id > Objects.size())
            throw std::invalid_argument("objectId is not valid for this stop");
        auto Values = Context.GetProperties(Objects[static_cast<std::size_t>(Id - 1)]);
        Json::Array Properties;
        Properties.reserve(Values.size());
        for (const auto& Item : Values)
        {
            auto Summary = ValueSummary(Item.Data);
            Summary.emplace("name", Json(PropertyName(Item.Key)));
            Summary.emplace("key", Json(ValueSummary(Item.Key)));
            Properties.emplace_back(std::move(Summary));
        }
        return {{"properties", Json(std::move(Properties))}, {"stopId", Json(StopId)}};
    }

    // 在协议线程中解析并分发入站 JSON-RPC 请求；需访问 VM 状态的命令仅在暂停时入队，由 VM 线程在 WaitWhilePaused
    // 中执行。
    void Dispatch(std::string_view Message) noexcept
    {
        std::optional<std::uint64_t> RequestId;
        try
        {
            if (Message.size() > MaxMessageBytes)
                throw std::invalid_argument("debug protocol message exceeds its size limit");
            auto Root = Protocol::ParseJson(Message);
            if (!Root.IsObject())
                throw std::invalid_argument("request must be an object");
            const auto& Request = Root.Members();
            auto IdValue = Find(Request, "id");
            if (!IdValue)
                throw std::invalid_argument("request id is required");
            RequestId = Integer(*IdValue, "id");
            auto MethodValue = Find(Request, "method");
            if (!MethodValue || !MethodValue->IsString())
                throw std::invalid_argument("request method is required");
            auto Method = MethodValue->String();
            const auto& Params = Parameters(Request);

            bool IsClosed;
            {
                std::lock_guard Lock(Mutex);
                IsClosed = Closed;
            }
            if (IsClosed)
            {
                Error(RequestId, "Closed", "debug target is closed");
                return;
            }

            if (Method == "Debugger.enable")
            {
                bool Accepted;
                {
                    std::lock_guard Lock(Mutex);
                    Accepted = !Closed;
                    if (Accepted)
                        Enabled = true;
                }
                if (!Accepted)
                {
                    Error(RequestId, "Closed", "debug target is closed");
                    return;
                }
                Result(*RequestId, {{"protocolVersion", Json("1.0")}});
                return;
            }
            if (Method == "Debugger.disable")
            {
                std::uint64_t OldStop = 0;
                bool WasPaused = false;
                std::deque<PendingCommand> Cancelled;
                {
                    std::lock_guard Lock(Mutex);
                    Enabled = false;
                    PauseRequested = false;
                    PauseOnErrors = false;
                    CurrentStep = Step::None;
                    WasPaused = Paused;
                    OldStop = StopId;
                    Paused = false;
                    Cancelled.swap(Pending);
                }
                Wake.notify_all();
                for (const auto& Command : Cancelled)
                    Error(Command.Id, "Cancelled", "debugger was disabled");
                Result(*RequestId);
                if (WasPaused)
                    Notify("Debugger.resumed", {{"stopId", Json(OldStop)}});
                return;
            }

            bool IsEnabled;
            {
                std::lock_guard Lock(Mutex);
                IsEnabled = Enabled;
            }
            if (!IsEnabled)
            {
                Error(RequestId, "NotEnabled", "Debugger.enable is required");
                return;
            }
            if (Method == "Runtime.runIfWaitingForDebugger")
            {
                {
                    std::lock_guard Lock(Mutex);
                    WaitingForDebugger = false;
                }
                Result(*RequestId);
                Wake.notify_all();
                return;
            }
            if (Method == "Debugger.setBreakpoint")
            {
                auto Module = Find(Params, "moduleId");
                auto Line = Find(Params, "line");
                auto Column = Find(Params, "column");
                auto Condition = Find(Params, "condition");
                if (!Module || !Module->IsString() || !Line)
                    throw std::invalid_argument("moduleId and line are required");
                auto LineNumber = Integer(*Line, "line");
                if (LineNumber == 0)
                    throw std::invalid_argument("line is one-based");
                std::optional<std::size_t> ColumnNumber;
                if (Column)
                {
                    auto Value = Integer(*Column, "column");
                    if (Value == 0)
                        throw std::invalid_argument("column is one-based");
                    ColumnNumber = static_cast<std::size_t>(Value);
                }
                std::string ConditionText;
                if (Condition)
                {
                    if (!Condition->IsString() || Condition->String().empty())
                        throw std::invalid_argument("condition must be a nonempty string");
                    if constexpr (!FEATHER_ENABLE_COMPILER)
                        throw std::invalid_argument("conditional breakpoints require compiler support");
                    ConditionText = Condition->String();
                }
                std::uint64_t BreakpointId;
                {
                    std::lock_guard Lock(Mutex);
                    BreakpointId = NextBreakpointId++;
                    Breakpoints.push_back({BreakpointId,
                                           Module->String(),
                                           static_cast<std::size_t>(LineNumber),
                                           ColumnNumber,
                                           std::move(ConditionText),
                                           std::nullopt,
                                           {}});
                }
                Result(*RequestId, {{"breakpointId", Json(BreakpointId)}});
                return;
            }
            if (Method == "Debugger.removeBreakpoint")
            {
                auto Id = Find(Params, "breakpointId");
                if (!Id)
                    throw std::invalid_argument("breakpointId is required");
                auto BreakpointId = Integer(*Id, "breakpointId");
                bool Removed;
                {
                    std::lock_guard Lock(Mutex);
                    auto Before = Breakpoints.size();
                    std::erase_if(Breakpoints, [&](const auto& Item) { return Item.Id == BreakpointId; });
                    Removed = Breakpoints.size() != Before;
                }
                if (!Removed)
                    Error(RequestId, "UnknownBreakpoint", "breakpointId was not found");
                else
                    Result(*RequestId);
                return;
            }
            if (Method == "Debugger.setPauseOnErrors")
            {
                auto EnabledValue = Find(Params, "enabled");
                if (!EnabledValue || !EnabledValue->IsBool())
                    throw std::invalid_argument("enabled must be a boolean");
                {
                    std::lock_guard Lock(Mutex);
                    PauseOnErrors = EnabledValue->Bool();
                }
                Result(*RequestId);
                return;
            }
            if (Method == "Debugger.pause")
            {
                {
                    std::lock_guard Lock(Mutex);
                    if (!Paused)
                        PauseRequested = true;
                }
                Result(*RequestId);
                return;
            }
            if (Method == "Debugger.resume" || Method == "Debugger.stepInto" || Method == "Debugger.stepOver" ||
                Method == "Debugger.stepOut" || Method == "Debugger.getStackTrace" ||
                Method == "Debugger.getVariables" || Method == "Debugger.getProperties" ||
                Method == "Debugger.evaluate" || Method == "Debugger.setVariable")
            {
                bool IsPaused;
                {
                    std::lock_guard Lock(Mutex);
                    IsPaused = Paused;
                    if (IsPaused)
                        Pending.push_back({*RequestId, std::move(Method), Params});
                }
                if (!IsPaused)
                {
                    Error(RequestId, "NotPaused", "the VM is not paused");
                    return;
                }
                Wake.notify_all();
                return;
            }
            Error(RequestId, "MethodNotFound", "unknown debug protocol method");
        }
        catch (const std::exception& Failure)
        {
            Error(RequestId, "InvalidRequest", Failure.what());
        }
        catch (...)
        {
            Error(RequestId, "InternalError", "unknown protocol failure");
        }
    }

    // 在 VM 线程暂停期间处理检查命令或恢复执行指令（resume/step），恢复时会清理本轮 stop 的对象句柄并取消积压请求。
    void ProcessPaused(const VmDebugContext& Context, PendingCommand Command)
    {
        try
        {
            if (Command.Method == "Debugger.getStackTrace")
            {
                Result(Command.Id, StackTrace(Context));
                return;
            }
            if (Command.Method == "Debugger.getVariables")
            {
                Result(Command.Id, Variables(Context, Command.Params));
                return;
            }
            if (Command.Method == "Debugger.getProperties")
            {
                Result(Command.Id, Properties(Context, Command.Params));
                return;
            }
            if (Command.Method == "Debugger.evaluate")
            {
                Result(Command.Id, Evaluate(Context, Command.Params));
                return;
            }
            if (Command.Method == "Debugger.setVariable")
            {
                Result(Command.Id, SetVariable(Context, Command.Params));
                return;
            }
            Step NextStep = Step::None;
            if (Command.Method == "Debugger.stepInto")
                NextStep = Step::Into;
            else if (Command.Method == "Debugger.stepOver")
                NextStep = Step::Over;
            else if (Command.Method == "Debugger.stepOut")
                NextStep = Step::Out;
            auto Frame = Context.GetFrame(0, false);
            std::uint64_t OldStop;
            std::deque<PendingCommand> Cancelled;
            {
                std::lock_guard Lock(Mutex);
                CurrentStep = NextStep;
                StepStart = Key(Frame);
                StepDepth = Context.GetFrameCount();
                OldStop = StopId;
                Paused = false;
                Objects.clear();
                ObjectIds.clear();
                Cancelled.swap(Pending);
            }
            Result(Command.Id);
            for (const auto& Item : Cancelled)
                Error(Item.Id, "NotPaused", "the VM resumed before this request was handled");
            Notify("Debugger.resumed", {{"stopId", Json(OldStop)}});
            Wake.notify_all();
        }
        catch (const std::exception& Failure)
        {
            Error(Command.Id, "InvalidRequest", Failure.what());
        }
    }

    // 阻塞 VM 线程直到调试器恢复或禁用，期间循环消费队列中的检视/求值/修改变量命令。
    void WaitWhilePaused(const VmDebugContext& Context)
    {
        while (true)
        {
            PendingCommand Command;
            {
                std::unique_lock Lock(Mutex);
                Wake.wait(Lock, [&] { return !Paused || !Enabled || !Pending.empty(); });
                if (!Paused || !Enabled)
                {
                    Objects.clear();
                    ObjectIds.clear();
                    return;
                }
                Command = std::move(Pending.front());
                Pending.pop_front();
            }
            ProcessPaused(Context, std::move(Command));
            std::lock_guard Lock(Mutex);
            if (!Paused)
            {
                Objects.clear();
                ObjectIds.clear();
                return;
            }
        }
    }

    // VM 安全点回调：检查外部暂停请求、单步命中条件、源码断点（含懒解析与条件表达式求值），命中后进入暂停循环。
    void SafePoint(const VmDebugContext& Context)
    {
        auto Frame = Context.GetFrame(0, false);
        auto Current = Key(Frame);
        std::string Reason;
        std::string Condition;
        std::string ConditionError;
        std::uint64_t ConditionalBreakpointId = 0;
        std::shared_ptr<ExpressionPlan> ConditionPlan;
        std::vector<Json::Object> ResolvedEvents;
        {
            std::lock_guard Lock(Mutex);
            if (!Enabled)
                return;
            if (PauseRequested)
            {
                PauseRequested = false;
                Reason = "pause";
            }
            if (Reason.empty() && CurrentStep != Step::None)
            {
                bool Different = !(Current == StepStart);
                bool Stop = CurrentStep == Step::Into   ? Different
                            : CurrentStep == Step::Over ? Different && Context.GetFrameCount() <= StepDepth
                                                        : Context.GetFrameCount() < StepDepth;
                if (Stop)
                {
                    Reason = "step";
                    CurrentStep = Step::None;
                }
            }
            if (Frame.Source && Frame.Breakable)
            {
                for (auto& Breakpoint : Breakpoints)
                {
                    bool Match = Breakpoint.Resolved
                                     ? *Breakpoint.Resolved == Current
                                     : Breakpoint.ModuleId == Frame.Source->ModuleId &&
                                           Breakpoint.Line == Frame.Source->Line &&
                                           (!Breakpoint.Column || *Breakpoint.Column == Frame.Source->Column);
                    if (!Match)
                        continue;
                    if (!Breakpoint.Resolved)
                    {
                        Breakpoint.Resolved = Current;
                        auto Fields = SourceFields(Frame);
                        Fields.emplace("breakpointId", Json(Breakpoint.Id));
                        ResolvedEvents.push_back(std::move(Fields));
                    }
                    if (Reason.empty() && !Breakpoint.Condition.empty())
                    {
                        Condition = Breakpoint.Condition;
                        ConditionalBreakpointId = Breakpoint.Id;
                        ConditionPlan = Breakpoint.ConditionPlan;
                    }
                    else
                        Reason = "breakpoint";
                    break;
                }
            }
        }
        for (auto& Event : ResolvedEvents)
            Notify("Debugger.breakpointResolved", std::move(Event));

        if (!Condition.empty() && Reason.empty())
        {
            try
            {
                ConditionPlan = CompileExpressionPlan(Context, 0, Condition, ConditionPlan);
                if (EvaluateExpression(Context, 0, ConditionPlan).IsTruthy())
                    Reason = "breakpoint";
            }
            catch (const std::exception& Failure)
            {
                ConditionError = Failure.what();
                Reason = "breakpoint";
            }
            bool StillPresent = false;
            {
                std::lock_guard Lock(Mutex);
                for (auto& Breakpoint : Breakpoints)
                {
                    if (Breakpoint.Id != ConditionalBreakpointId || Breakpoint.Condition != Condition)
                        continue;
                    StillPresent = true;
                    if (ConditionPlan)
                        Breakpoint.ConditionPlan = ConditionPlan;
                    break;
                }
            }
            if (!StillPresent)
                return;
        }
        if (Reason.empty())
            return;
        {
            std::lock_guard Lock(Mutex);
            if (!Enabled)
                return;
            Paused = true;
            ++StopId;
            Objects.clear();
            ObjectIds.clear();
        }
        auto PausedFields = SourceFields(Frame);
        PausedFields.emplace("reason", Json(Reason));
        PausedFields.emplace("stopId", Json(StopId));
        if (!ConditionError.empty())
            PausedFields.emplace("conditionError", Json(std::move(ConditionError)));
        Notify("Debugger.paused", std::move(PausedFields));

        WaitWhilePaused(Context);
    }

    // VM 错误回调：在启用 PauseOnErrors 时于出错位置触发暂停并附带错误对象摘要。
    void ErrorPoint(const VmDebugContext& Context, const Value& ErrorValue, DebugErrorOrigin Origin)
    {
        auto Frame = Context.GetFrame(0, false);
        Json::Object ErrorSummary;
        std::uint64_t CurrentStop;
        {
            std::lock_guard Lock(Mutex);
            if (!Enabled || !PauseOnErrors)
                return;
            Paused = true;
            CurrentStop = ++StopId;
            Objects.clear();
            ObjectIds.clear();
            ErrorSummary = ValueSummary(ErrorValue);
        }
        auto Fields = SourceFields(Frame);
        Fields.emplace("error", Json(std::move(ErrorSummary)));
        Fields.emplace("origin", Json(Origin == DebugErrorOrigin::Operation ? "operation" : "functionReturn"));
        Fields.emplace("reason", Json("error"));
        Fields.emplace("stopId", Json(CurrentStop));
        Notify("Debugger.paused", std::move(Fields));
        WaitWhilePaused(Context);
    }

    void Finished(bool Faulted)
    {
        bool SendEvent;
        std::deque<PendingCommand> Cancelled;
        {
            std::lock_guard Lock(Mutex);
            SendEvent = Enabled;
            Paused = false;
            PauseRequested = false;
            CurrentStep = Step::None;
            Cancelled.swap(Pending);
            Objects.clear();
            ObjectIds.clear();
        }
        Wake.notify_all();
        for (const auto& Command : Cancelled)
            Error(Command.Id, "ExecutionFinished", "execution finished before this request was handled");
        if (SendEvent)
            Notify("Debugger.executionFinished", {{"faulted", Json(Faulted)}});
    }

    void Close() noexcept
    {
        {
            std::lock_guard Lock(Mutex);
            Closed = true;
            Enabled = false;
            Paused = false;
            PauseRequested = false;
            CurrentStep = Step::None;
            WaitingForDebugger = false;
            Pending.clear();
        }
        Wake.notify_all();
    }

    std::shared_ptr<DebugChannel> Channel;
    std::size_t MaxMessageBytes;
    std::mutex Mutex;
    std::condition_variable Wake;
    bool Enabled = false;
    bool Closed = false;
    bool Paused = false;
    bool PauseRequested = false;
    bool PauseOnErrors = false;
    bool WaitingForDebugger = false;
    bool ReportEachExecution = true;
    std::uint64_t StopId = 0;
    std::uint64_t NextBreakpointId = 1;
    std::vector<Breakpoint> Breakpoints;
    std::deque<PendingCommand> Pending;
    Step CurrentStep = Step::None;
    LocationKey StepStart;
    std::size_t StepDepth = 0;
    std::unordered_map<Object*, std::uint64_t> ObjectIds;
    std::vector<Value> Objects;
};

DebugTarget::DebugTarget(std::shared_ptr<DebugChannel> Channel, DebugTargetOptions Options)
    : State(std::make_unique<Impl>(std::move(Channel), Options))
{
}

DebugTarget::~DebugTarget()
{
    State->Close();
}

void DebugTarget::DispatchProtocolMessage(std::string_view Message) noexcept
{
    State->Dispatch(Message);
}

bool DebugTarget::WaitForExecutionPermission() noexcept
{
    std::unique_lock Lock(State->Mutex);
    State->Wake.wait(Lock, [&] { return !State->WaitingForDebugger || State->Closed; });
    return !State->Closed;
}

void DebugTarget::NotifyExecutionFinished(bool Faulted) noexcept
{
    try
    {
        State->Finished(Faulted);
    }
    catch (...)
    {
    }
}

void DebugTarget::Close() noexcept
{
    State->Close();
}

void DebugTarget::OnSafePoint(const VmDebugContext& Context)
{
    try
    {
        State->SafePoint(Context);
    }
    catch (...)
    {
        std::lock_guard Lock(State->Mutex);
        State->Enabled = false;
        State->Paused = false;
        State->Wake.notify_all();
    }
}

void DebugTarget::OnError(const VmDebugContext& Context, const Value& Error, DebugErrorOrigin Origin)
{
    try
    {
        State->ErrorPoint(Context, Error, Origin);
    }
    catch (...)
    {
        std::lock_guard Lock(State->Mutex);
        State->Enabled = false;
        State->Paused = false;
        State->Wake.notify_all();
    }
}

void DebugTarget::OnExecutionFinished(bool Faulted)
{
    try
    {
        if (State->ReportEachExecution)
            State->Finished(Faulted);
    }
    catch (...)
    {
    }
}

} // namespace Feather
