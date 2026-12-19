#include <Feather/Import.h>
#include <Feather/Compiler.h>

#include <iostream>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>

using namespace Feather;

namespace
{
void Check(bool Good, const char* Message)
{
    if (!Good)
        throw std::runtime_error(Message);
}

using Event = std::pair<std::string, std::string>;

class CaptureCall final : public NativeObject
{
public:
    CaptureCall(std::string Name, std::vector<Event>& Events) : Name(std::move(Name)), Events(Events)
    {
    }

    ObjectType GetObjectType() const override
    {
        return ObjectType::Host;
    }

    bool IsCallable() const override
    {
        return true;
    }

    Value Call(std::span<const Value> Arguments) override
    {
        if (Arguments.size() != 1 || Arguments[0].GetType() != ValueType::String)
            throw std::runtime_error("quick operator must receive one string");
        Events.emplace_back(Name, Arguments[0].AsString());
        return {};
    }

private:
    std::string Name;
    std::vector<Event>& Events;
};

class EchoCall final : public NativeObject
{
public:
    ObjectType GetObjectType() const override
    {
        return ObjectType::Host;
    }

    bool IsCallable() const override
    {
        return true;
    }

    Value Call(std::span<const Value> Arguments) override
    {
        if (Arguments.size() != 1 || Arguments[0].GetType() != ValueType::String)
            throw std::runtime_error("hostEcho expects one string");
        return Arguments[0];
    }
};

class HostData final : public NativeObject
{
public:
    ObjectType GetObjectType() const override
    {
        return ObjectType::Host;
    }

    Value GetMember(const Value& Key) override
    {
        if (Key.GetType() == ValueType::String && Key.AsString() == "value")
            return Value::Number(17);
        return Value::Error("unknown host member");
    }
};
} // namespace

int RunQuickTests(int, char**)
{
    try
    {
        auto Compiled = Compile(R"(
            /* a multiline comment before the first quick line
               &inside the comment */
            // A regular comment is skipped by the lexer.
              >你好，我是XXX  // ignored
            #接受|拒绝
            $https:\//example.com
            &  保留前导空格  
            __quick_operator_hash("explicit");
            def later() {
                >inside \//not-comment // ignored
            }
            typedef Predicate = (number) -> bool;
            def positive(n: number): bool { return n > 0; }
            def inlineGreater(): bool {
                >=quick text
                var predicate: Predicate = positive;
                return predicate(1);
            }
            def literal() { return "//"; }
            def callHost() { return hostEcho("called"); }
            def readHost() { return hostObject.value; }
            import hostObject;
        )",
                                [](std::string_view) { return Compile("export var value: number;"); },
                                {{"hostEcho", "(string)->string"}});
        Vm Machine(Compiled.Program);
        std::vector<Event> Events;
        for (const auto* Name : {"__quick_operator_right_angle_bucket", "__quick_operator_hash",
                                 "__quick_operator_dollar", "__quick_operator_ampersand"})
            Machine.RegisterNativeFunction(Name, std::make_shared<CaptureCall>(Name, Events));
        Machine.RegisterNativeFunction("hostEcho", std::make_shared<EchoCall>());
        RegisterModuleImport(Machine, [](std::string_view, std::string_view)
                             { return Value::FromObject(std::make_shared<HostData>()); });
        Compiled.Initialize(Machine);
        Check(Events == std::vector<Event>{{"__quick_operator_right_angle_bucket", "你好，我是XXX"},
                                           {"__quick_operator_hash", "接受|拒绝"},
                                           {"__quick_operator_dollar", "https://example.com"},
                                           {"__quick_operator_ampersand", "  保留前导空格"},
                                           {"__quick_operator_hash", "explicit"}},
              "top-level quick operator mapping or text");
        Machine.Run(Compiled.Functions.at("later"));
        Check(Events.size() == 6 &&
                  Events.back() == Event{"__quick_operator_right_angle_bucket", "inside //not-comment"},
              "block quick operator or escaped comment");
        Check(Machine.Run(Compiled.Functions.at("inlineGreater")).AsBool() &&
                  Events.back() == Event{"__quick_operator_right_angle_bucket", "=quick text"},
              "line-leading >=, inline > or function type arrow");
        Check(Machine.Run(Compiled.Functions.at("literal")).AsString() == "//", "normal string comments changed");
        Check(Machine.Run(Compiled.Functions.at("callHost")).AsString() == "called",
              "host native function was not callable from script");
        Check(Machine.Run(Compiled.Functions.at("readHost")).AsNumber() == 17,
              "host object was not available from script");

        auto EndOfFile = Compile("#tail   ");
        Vm Another(EndOfFile.Program);
        Another.RegisterNativeFunction("__quick_operator_hash",
                                       std::make_shared<CaptureCall>("__quick_operator_hash", Events));
        EndOfFile.Initialize(Another);
        Check(Events.back() == Event{"__quick_operator_hash", "tail"}, "EOF quick line");

        try
        {
            (void)Compile("var x = 1; #not-at-line-start\n");
        }
        catch (const std::runtime_error&)
        {
            std::cout << "Quick operator tests passed\n";
            return 0;
        }
        throw std::runtime_error("inline quick operator accepted");
    }
    catch (const std::exception& Failure)
    {
        std::cerr << "Quick operator tests failed: " << Failure.what() << '\n';
        return 1;
    }
}
