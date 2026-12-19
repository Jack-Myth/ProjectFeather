#include "../src/Cli/NativeModules.h"
#include <Feather/Compiler.h>
#include <Feather/Import.h>
#include <fstream>
#include <iostream>

using namespace Feather;

int main(int Count, char** Args)
{
    try
    {
        if (Count != 2)
            throw std::runtime_error("missing module directory");
        std::filesystem::path Dir = Args[1];
        std::ifstream In(Dir / "collections.fdecl");
        auto Schema = CompileNativeDeclarations(std::string{std::istreambuf_iterator<char>(In), {}});
        DeclarationResolver Resolve = [&](std::string_view)
        {
            return Schema;
        };
        auto Reject = [&](std::string Statement, std::string_view Diagnostic)
        {
            try
            {
                Compile("import collections; " + Statement, Resolve);
            }
            catch (const std::exception& E)
            {
                if (std::string_view(E.what()).find(Diagnostic) != std::string_view::npos)
                    return;
                throw;
            }
            throw std::runtime_error("unexpected compile success: " + Statement);
        };
        Reject("var m=collections.Map<string, number>.Create(); m[9]=1;", "expected string");
        Reject("var m=collections.Map<string, number>.Create(); m[\"x\"]=false;", "expected number");
        Reject("var s=collections.Set<string>.Create(); s.Add(1);", "expected string");

        auto Program = Compile(R"(
            import collections;
            class Item { var Index: number; }
            var m = collections.Map<Item, Item>.Create();
            var s = collections.Set<Item>.Create();
            var arrayRoot: Array<Item> = [];
            var snapshot: Array<Item> = [];
            def InsertYoung() {
                var first = Item(); first.Index = 31;
                var second = Item(); second.Index = 42;
                arrayRoot.Insert(0, first);
                arrayRoot.Insert(0, second);
                snapshot = arrayRoot.Slice(0);
                arrayRoot.Clear();
                arrayRoot.Insert(0, Item());
                arrayRoot[0].Index = 53;
            }
            def VerifyArrays() {
                if (arrayRoot.Pop().Index != 53 || snapshot.IndexOf(snapshot[1]) != 1 ||
                    snapshot.Pop().Index != 31 || snapshot.Pop().Index != 42) {
                    throw Error("array entries changed after collection");
                }
            }
            def Fill() {
                var i = 0;
                while (i < 4096) {
                    var k = Item(); k.Index = i;
                    var v = Item(); v.Index = i + 1;
                    var elem = Item(); elem.Index = i + 2;
                    m[k] = v; s.Add(elem);
                    i = i + 1;
                }
            }
            def Verify() {
                var keys = m.Keys(); var items = s.ToArray();
                var i = 0;
                while (i < 4096) {
                    var k = keys[i]; var v = m[k]; var elem = items[i];
                    if ((k.Index == i && v.Index == i + 1 && elem.Index == i + 2 && s.Has(elem)) == false) {
                        throw Error("corrupt object after GC");
                    }
                    v.Index = i + 8; elem.Index = i + 9;
                    if ((m[k].Index == i + 8 && s.Remove(elem) && s.Add(elem)) == false) { throw Error("post-GC write"); }
                    i = i + 1;
                }
            }
            def Drop() { m.Clear(); s.Clear(); }
            def MakeCycle() {
                var map = collections.Map<dynamic, dynamic>.Create();
                var set = collections.Set<dynamic>.Create();
                map.Set(set, map);
                set.Add(map);
            }
        )",
                               Resolve);
        Cli::NativeModules Modules(std::cin, std::cout);
        Vm Machine(Program.Program);
        auto Module = Modules.Resolve(Machine, "collections", {Dir}).value();
        RegisterModuleImport(Machine, [&](std::string_view, std::string_view) { return Module; });
        auto Check = [](const Value& V)
        {
            if (V.IsError())
                throw std::runtime_error(static_cast<ErrorObject*>(V.AsObject())->GetMessage());
        };
        Check(Program.Initialize(Machine));
        Machine.CollectGarbage(); // Promote the backing arrays before inserting young objects.
        Check(Machine.Run(Program.Functions.at("InsertYoung"), {}));
        Machine.CollectGarbage();
        Check(Machine.Run(Program.Functions.at("VerifyArrays"), {}));
        Check(Machine.Run(Program.Functions.at("Fill"), {}));
        Machine.CollectGarbage();
        Check(Machine.Run(Program.Functions.at("Verify"), {}));
        Check(Machine.Run(Program.Functions.at("Drop"), {}));
        if (Machine.CollectGarbage() < 4096 * 3)
            throw std::runtime_error("Clear retained collection entries");
        auto Baseline = Machine.GetScriptObjectCount();
        Check(Machine.Run(Program.Functions.at("MakeCycle"), {}));
        Machine.CollectGarbage();
        if (Machine.GetScriptObjectCount() != Baseline)
            throw std::runtime_error("unreachable collection cycle retained");
        Modules.ReleaseRoots();
        return 0;
    }
    catch (const std::exception& E)
    {
        std::cerr << E.what() << '\n';
        return 1;
    }
}
