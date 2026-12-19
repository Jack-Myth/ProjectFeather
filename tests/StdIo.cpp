#include <Feather/Compiler.h>
#include <Feather/Import.h>
#include <Feather/NativeClass.h>
#include <Feather/NativeModule.h>
#include "../modules/stdio/StdIo.h"

#include <filesystem>
#include <fstream>
#include <iostream>
#include <span>
#include <random>
#include <chrono>
#include <cmath>
#include <sstream>
#include <stdexcept>

using namespace Feather;

namespace
{

void Check(bool Good, const char* Message)
{
    if (!Good)
        throw std::runtime_error(Message);
}

bool ErrorMessage(const Value& V, std::string_view Text)
{
    return V.IsError() && static_cast<ErrorObject*>(V.AsObject())->GetMessage() == Text;
}

Value Call(Value Object, const char* Name, std::vector<Value> Arguments = {})
{
    auto* Native = dynamic_cast<NativeObject*>(Object.AsObject());
    Check(Native != nullptr, "expected native standard library object");
    if (auto* Type = Native->GetInstanceClass(); Type && Type->HasMethod(Name))
    {
        Arguments.insert(Arguments.begin(), Object);
        return Type->FindMethod(Name).AsNativeObject()->Call(Arguments);
    }
    auto Function = Native->GetMember(Value::String(Name));
    Check(!Function.IsError(), "standard library method is missing");
    return dynamic_cast<NativeObject*>(Function.AsObject())->Call(Arguments);
}

Value Member(Value Object, const char* Name)
{
    auto* Native = dynamic_cast<NativeObject*>(Object.AsObject());
    Check(Native != nullptr, "expected native standard library object");
    return Native->GetMember(Value::String(Name));
}

struct TempTree
{
    std::filesystem::path Root;

    TempTree()
    {
        do
        {
            Root = std::filesystem::temp_directory_path() / ("feather-stdio-" + std::to_string(std::random_device{}()));
        } while (!std::filesystem::create_directory(Root));
    }

    ~TempTree()
    {
        std::error_code Ignored;
        std::filesystem::remove_all(Root, Ignored);
    }
};

Value PathValue(const std::filesystem::path& Path)
{
    auto Bytes = Path.u8string();
    return Value::String(std::string(Bytes.begin(), Bytes.end()));
}

void CheckFiles(Value IO, const std::filesystem::path& Root, Value Buffer)
{
    auto Directory = Root / u8"文件" / u8"目录";
    auto Dir = PathValue(Directory);
    auto Path = PathValue(Directory / u8"雪.txt");
    auto Copy = PathValue(Directory / u8"副本");
    auto Temp = Call(IO, "TempDir");
    Check(std::filesystem::equivalent(
              std::filesystem::path(std::u8string(Temp.AsString().begin(), Temp.AsString().end())),
              std::filesystem::temp_directory_path()),
          "TempDir");
    Check(!Call(IO, "Exists", {Dir}).AsBool(), "absent directory");
    Check(Call(IO, "Stat", {Dir}).IsError(), "missing stat");
    Check(Call(IO, "CreateDirectories", {Dir}).AsBool(), "nested directory");
    Check(Call(IO, "WriteAllBytes", {Path, Buffer}).AsBool(), "write all bytes");
    Check(Call(IO, "ReadAllText", {Path}).IsError(), "invalid UTF-8 file");
    auto Bytes = Call(IO, "ReadAllBytes", {Path});
    Check(Call(Bytes, "Get", {Value::Number(0)}).AsByte() == 0 &&
              Call(Bytes, "Get", {Value::Number(1)}).AsByte() == 255,
          "binary round trip");
    auto Entries = Call(IO, "ListDir", {Dir});
    Check(Entries.AsScriptObject()->GetArrayLength() == 1 &&
              Entries.AsScriptObject()->GetArrayElement(0).Equals(PathValue(std::filesystem::path(u8"雪.txt"))),
          "directory names");
    auto Info = Call(IO, "Stat", {Path});
    Check(Info.AsNativeObject()->GetInstanceClass()->GetId().Name == "IO.FileStat", "nested FileStat identity");
    Check(Info.AsNativeObject()->SetMember(Value::String("Size"), Value::Number(0)).IsError(), "mutable file stat");
    auto Field = [&](const char* Name)
    {
        return Member(Info, Name);
    };
    Check(Field("Exists").AsBool() && Field("IsFile").AsBool() && !Field("IsDirectory").AsBool() &&
              !Field("IsSymlink").AsBool() && Field("Size").AsNumber() == 2,
          "file metadata");
    double Now = std::chrono::duration<double>(std::chrono::system_clock::now().time_since_epoch()).count();
    Check(std::abs(Now - Field("ModifiedTime").AsNumber()) < 60, "Unix timestamp");
    Check(Call(IO, "CopyFile", {Path, Copy}).AsBool(), "copy");
    Check(Call(IO, "CopyFile", {Path, Copy}).IsError(), "copy overwrote existing destination");
    Check(Call(IO, "CopyFile", {Path, Copy, Value::Bool(true)}).AsBool(), "explicit overwrite");
    auto Content = Value::String("雪\r\n\nlast");
    Check(Call(IO, "WriteAllText", {Path, Content}).AsBool(), "write text");
    Check(Call(IO, "Rename", {Path, Copy}).AsBool() && !Call(IO, "Exists", {Path}).AsBool(), "replace destination");
    Check(Call(IO, "ReadAllText", {Copy}).Equals(Content), "UTF-8 round trip");
    auto Handle = Call(IO, "OpenFile", {Copy, Value::String("r+")});
    Check(Call(Handle, "IsOpen").AsBool() && !Call(Handle, "IsEof").AsBool(), "open and readable");
    Check(Call(Handle, "Flush").AsBool(), "flush");
    Check(Call(Handle, "ReadLine").AsString() == "雪", "CRLF line");
    Check(Call(Handle, "ReadLine").AsString().empty(), "blank line");
    Check(Call(Handle, "ReadLine").AsString() == "last", "unterminated last line");
    Check(Call(Handle, "IsEof").AsBool() && ErrorMessage(Call(Handle, "ReadLine"), "end of file"), "line EOF");
    Check(Call(Handle, "Close").AsBool() && Call(Handle, "Flush").IsError(), "closed flush");
    Check(!Call(Handle, "IsOpen").AsBool(), "closed state");
    Handle = Call(Member(IO, "FileHandle"), "Open", {Copy, Value::String("w+")});
    Check(Call(Handle, "IsEof").AsBool(), "empty file");
    Check(Call(Handle, "WriteBytes", {Buffer}).AsNumber() == 2, "write binary buffer");
    Check(Call(Handle, "WriteByte", {Value::Byte(10)}).AsNumber() == 1, "write byte");
    Check(Call(Handle, "Seek", {Value::Number(2), Value::String("start")}).AsNumber() == 2, "seek to newline");
    Check(!Call(Handle, "IsEof").AsBool() && !Call(Handle, "IsEof").AsBool(), "peek consumed final newline");
    Check(Call(Handle, "ReadLine").AsString().empty() && Call(Handle, "IsEof").AsBool(), "newline at EOF");
    Check(Call(Handle, "Close").AsBool(), "close");
    Check(Call(IO, "RemoveDirectory", {Copy}).IsError(), "directory removal accepted file");
    Check(Call(IO, "RemoveFile", {Copy}).AsBool(), "remove file");
    Check(Call(IO, "RemoveFile", {Dir}).IsError(), "file removal accepted directory");
    Check(Call(IO, "RemoveDirectory", {Dir}).AsBool(), "remove directory");
    Check(Call(IO, "CreateDirectories", {Dir}).AsBool(), "recreate nested directory");
    Check(Call(IO, "RemoveAll", {PathValue(Directory.parent_path())}).AsBool() && !Call(IO, "Exists", {Dir}).AsBool(),
          "recursive removal");
}

} // namespace

int RunStdIoTests(int, char**)
{
    try
    {
        std::istringstream Input("first line\n");
        std::ostringstream Output;
        Vm LibraryVm(std::make_shared<Module>());
        StdIoLibrary Library(LibraryVm, Input, Output);
        auto Stdio = Library.GetModule();
        auto Console = Member(Stdio, "Console");
        Check(!Call(Console, "Print", {Value::String("prompt: ")}).IsError(), "Print failed");
        Check(!Call(Console, "PrintLine", {Value::Number(42)}).IsError(), "PrintLine failed");
        Check(Output.str() == "prompt: 42\n", "console output mismatch");
        std::ostringstream Errors;
        auto* Original = std::cerr.rdbuf(Errors.rdbuf());
        auto Plain = Call(Console, "PrintError", {Value::String("error ")});
        auto Line = Call(Console, "PrintErrorLine", {Value::Number(42)});
        std::cerr.rdbuf(Original);
        Check(!Plain.IsError() && !Line.IsError() && Errors.str() == "error 42\n", "stderr output mismatch");
        Check(Call(Console, "InputLine").AsString() == "first line", "InputLine mismatch");
        Check(ErrorMessage(Call(Console, "InputLine"), "end of input"), "unexpected console EOF result");
        Check(Call(Console, "Print", {Member(Stdio, "IO")}).IsError(), "printing objects should fail");
        std::istringstream InvalidInput(std::string("\xff\n", 2));
        std::ostringstream IgnoredOutput;
        Vm InvalidVm(std::make_shared<Module>());
        StdIoLibrary InvalidConsole(InvalidVm, InvalidInput, IgnoredOutput);
        Check(Call(Member(InvalidConsole.GetModule(), "Console"), "InputLine").IsError(),
              "invalid UTF-8 console input should fail");

        NativeRegistry Registry(StdIoModuleGuid, "stdio");
        ExportStdIo(Registry);
        auto Schema = CompileNativeDeclarations(Registry.Declaration().Describe());
        auto Program = Compile("def main() { stdio.Console.PrintLine(\"script\"); "
                               "var f = stdio.IO.FileHandle.Open(testPath, \"w+\"); "
                               "f.WriteText(\"A\\nB\"); "
                               "f.Seek(0, \"start\"); "
                               "var data = f.Read(3); "
                               "var position = f.Tell(); "
                               "f.Close(); "
                               "return data.Get(2) + position; } "
                               "import stdio;",
                               [&](std::string_view) { return Schema; }, {{"testPath", "string"}});
        Vm Machine(Program.Program);
        StdIoLibrary ScriptLibrary(Machine, Input, Output);
        RegisterModuleImport(Machine, [&ScriptLibrary](std::string_view, std::string_view Specifier)
                             { return Specifier == "stdio" ? ScriptLibrary.GetModule() : Value{}; });
        TempTree Tree;
        auto Path = Tree.Root / "script.bin";
        Machine.SetGlobal("testPath", PathValue(Path));
        auto Result = Program.Initialize(Machine);
        Check(!Result.IsError(), "script initializer failed");
        Check(Machine.GetGlobal("Console").IsError() && Machine.GetGlobal("IO").IsError(),
              "standard IO should not be available as direct globals");
        Check(Machine.GetGlobal("stdio").AsObject() == ScriptLibrary.GetModule().AsObject(),
              "top-level import did not create a global value");
        Result = Machine.Run(Program.Functions.at("main"));
        if (Result.IsError())
        {
            auto* Failure = dynamic_cast<ErrorObject*>(Result.AsObject());
            throw std::runtime_error(Failure ? Failure->GetMessage() : "script returned Error");
        }
        Check(Result.GetType() == ValueType::Number && Result.AsNumber() == 69, "script file round trip failed");
        std::ifstream File(Path, std::ios::binary);
        std::string Bytes((std::istreambuf_iterator<char>(File)), std::istreambuf_iterator<char>());
        Check(Bytes == std::string("A\nB", 3), "file bytes were changed");
        File.close();
        {
            std::ofstream Binary(Path, std::ios::binary | std::ios::trunc);
            Binary.write("\0\xff", 2);
        }
        auto IO = Member(Stdio, "IO");
        auto Handle = Call(IO, "OpenFile", {PathValue(Path), Value::String("r")});
        Check(!Handle.IsError(), "binary file open failed");
        auto Buffer = Call(Handle, "Read", {Value::Number(2)});
        Check(Call(Buffer, "Get", {Value::Number(1)}).AsNumber() == 255, "non-UTF-8 byte was changed");
        auto Empty = Call(Handle, "Read", {Value::Number(2)});
        auto* NativeEmpty = dynamic_cast<NativeObject*>(Empty.AsObject());
        Check(NativeEmpty->GetMember(Value::String("Length")).AsNumber() == 0, "EOF should return an empty ByteBuffer");
        Check(Call(Buffer, "ToString").IsError(), "invalid UTF-8 must not become a string");
        Check(Call(Handle, "WriteText", {Value::String("bad")}).IsError(), "read-only file should reject writes");
        Check(Call(Handle, "Close").AsBool(), "binary file close failed");
        Check(Call(Handle, "Close").IsError(), "double close should fail");
        CheckFiles(IO, Tree.Root, Buffer);

        Check(Call(IO, "OpenFile", {Value::String("unused"), Value::String("invalid")}).IsError(),
              "invalid mode should fail");
        for (auto Name : {"Read", "ReadLine", "Write", "Seek", "Tell", "Flush", "CloseFile"})
            Check(Member(IO, Name).IsError(), "procedural file method still exported");
        Check(Library.GetModule().AsObject() == Stdio.AsObject(), "stdio import should preserve identity");
        Check(Member(Stdio, "unknown").IsError(), "unknown stdio member should fail");
        std::cout << "StdIo tests passed\n";
        return 0;
    }
    catch (const std::exception& Failure)
    {
        std::cerr << "StdIo tests failed: " << Failure.what() << '\n';
        return 1;
    }
}
