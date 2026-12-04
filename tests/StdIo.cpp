#include <Feather/Compiler.h>
#include <Feather/Import.h>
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

namespace {

void Check(bool Good, const char* Message) {
    if (!Good) throw std::runtime_error(Message);
}

Value Call(Value Object, const char* Name, std::vector<Value> Arguments = {}) {
    auto* Native = dynamic_cast<NativeObject*>(Object.AsObject());
    Check(Native != nullptr, "expected native standard library object");
    auto Function = Native->GetMember(Value::String(Name));
    Check(!Function.IsError(), "standard library method is missing");
    return dynamic_cast<NativeObject*>(Function.AsObject())->Call(Arguments);
}
Value Member(Value Object, const char* Name) {
    auto* Native = dynamic_cast<NativeObject*>(Object.AsObject());
    Check(Native != nullptr, "expected native standard library object");
    return Native->GetMember(Value::String(Name));
}

struct TempTree {
    std::filesystem::path Root;
    TempTree() {
        do {
            Root = std::filesystem::temp_directory_path() / ("feather-stdio-" + std::to_string(std::random_device{}()));
        } while (!std::filesystem::create_directory(Root));
    }
    ~TempTree() {
        std::error_code Ignored;
        std::filesystem::remove_all(Root, Ignored);
    }
};

Value PathValue(const std::filesystem::path& Path) {
    auto Bytes = Path.u8string();
    return Value::String(std::string(Bytes.begin(), Bytes.end()));
}

void CheckFiles(Value IO, const std::filesystem::path& Root, Value Buffer) {
    auto Directory = Root / u8"文件" / u8"目录";
    auto Dir = PathValue(Directory);
    auto Path = PathValue(Directory / u8"雪.txt");
    auto Copy = PathValue(Directory / u8"副本");
    auto Temp = Call(IO, "TempDir");
    Check(std::filesystem::equivalent(std::filesystem::path(std::u8string(Temp.AsString().begin(), Temp.AsString().end())),
                                      std::filesystem::temp_directory_path()), "TempDir");
    Check(!Call(IO, "Exists", {Dir}).AsBool(), "absent directory");
    Check(Call(IO, "Stat", {Dir}).IsError(), "missing stat");
    Check(Call(IO, "CreateDirectories", {Dir}).AsBool(), "nested directory");
    Check(Call(IO, "WriteAllBytes", {Path, Buffer}).AsBool(), "write all bytes");
    Check(Call(IO, "ReadAllText", {Path}).IsError(), "invalid UTF-8 file");
    auto Bytes = Call(IO, "ReadAllBytes", {Path});
    Check(Call(Bytes, "Get", {Value::Number(0)}).AsByte() == 0 &&
          Call(Bytes, "Get", {Value::Number(1)}).AsByte() == 255, "binary round trip");
    auto Entries = Call(IO, "ListDir", {Dir});
    Check(Entries.AsScriptObject()->GetArrayLength() == 1 &&
          Entries.AsScriptObject()->GetArrayElement(0).Equals(PathValue(std::filesystem::path(u8"雪.txt"))), "directory names");
    auto Info = Call(IO, "Stat", {Path});
    auto Field = [&](const char* Name) { return Info.AsScriptObject()->GetRaw(Value::String(Name)).value(); };
    Check(Field("Exists").AsBool() && Field("IsFile").AsBool() && !Field("IsDirectory").AsBool() &&
          !Field("IsSymlink").AsBool() && Field("Size").AsNumber() == 2, "file metadata");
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
    Check(Call(IO, "Flush", {Handle}).AsBool(), "flush");
    Check(Call(IO, "ReadLine", {Handle}).AsString() == "雪", "CRLF line");
    Check(Call(IO, "ReadLine", {Handle}).AsString().empty(), "blank line");
    Check(Call(IO, "ReadLine", {Handle}).AsString() == "last", "unterminated last line");
    Check(Call(IO, "ReadLine", {Handle}).GetType() == ValueType::Null, "line EOF");
    Check(Call(IO, "CloseFile", {Handle}).AsBool() && Call(IO, "Flush", {Handle}).IsError(), "closed flush");
    Check(Call(IO, "RemoveDirectory", {Copy}).IsError(), "directory removal accepted file");
    Check(Call(IO, "RemoveFile", {Copy}).AsBool(), "remove file");
    Check(Call(IO, "RemoveFile", {Dir}).IsError(), "file removal accepted directory");
    Check(Call(IO, "RemoveDirectory", {Dir}).AsBool(), "remove directory");
    Check(Call(IO, "CreateDirectories", {Dir}).AsBool(), "recreate nested directory");
    Check(Call(IO, "RemoveAll", {PathValue(Directory.parent_path())}).AsBool() && !Call(IO, "Exists", {Dir}).AsBool(),
          "recursive removal");
}

} // namespace

int main() {
    try {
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
        Check(Call(Console, "InputLine").GetType() == ValueType::Null, "EOF should return null");
        Check(Call(Console, "Print", {Member(Stdio, "IO")}).IsError(), "printing objects should fail");
        std::istringstream InvalidInput(std::string("\xff\n", 2));
        std::ostringstream IgnoredOutput;
        Vm InvalidVm(std::make_shared<Module>());
        StdIoLibrary InvalidConsole(InvalidVm, InvalidInput, IgnoredOutput);
        Check(Call(Member(InvalidConsole.GetModule(), "Console"), "InputLine").IsError(),
              "invalid UTF-8 console input should fail");

        auto Program = Compile(
            "def main() { stdio.Console.PrintLine(\"script\"); "
            "var f = stdio.IO.OpenFile(testPath, \"w+\"); "
            "stdio.IO.Write(f, \"A\\nB\"); "
            "stdio.IO.Seek(f, 0, \"start\"); "
            "var data = stdio.IO.Read(f, 3); "
            "var position = stdio.IO.Tell(f); "
            "stdio.IO.CloseFile(f); "
            "return data.Get(2) + position; } "
            "import stdio;", {}, {{"testPath", "string"}});
        Vm Machine(Program.Program);
        StdIoLibrary ScriptLibrary(Machine, Input, Output);
        RegisterModuleImport(Machine, [&ScriptLibrary](std::string_view, std::string_view Specifier) {
            return Specifier == "stdio" ? ScriptLibrary.GetModule() : Value{};
        });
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
        if (Result.IsError()) {
            auto* Failure = dynamic_cast<ErrorObject*>(Result.AsObject());
            throw std::runtime_error(Failure ? Failure->GetMessage() : "script returned Error");
        }
        Check(Result.GetType() == ValueType::Number && Result.AsNumber() == 69,
              "script file round trip failed");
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
        auto Buffer = Call(IO, "Read", {Handle, Value::Number(2)});
        Check(Call(Buffer, "Get", {Value::Number(1)}).AsNumber() == 255,
              "non-UTF-8 byte was changed");
        auto Empty = Call(IO, "Read", {Handle, Value::Number(2)});
        auto* NativeEmpty = dynamic_cast<NativeObject*>(Empty.AsObject());
        Check(NativeEmpty->GetMember(Value::String("Length")).AsNumber() == 0,
              "EOF should return an empty ByteBuffer");
        Check(Call(Buffer, "ToString").IsError(), "invalid UTF-8 must not become a string");
        Check(Call(IO, "Write", {Handle, Value::String("bad")}).IsError(),
              "read-only file should reject writes");
        Check(Call(Member(InvalidConsole.GetModule(), "IO"), "Tell", {Handle}).IsError(),
              "another library must reject a foreign file handle");
        Check(Call(IO, "CloseFile", {Handle}).AsBool(), "binary file close failed");
        Check(Call(IO, "CloseFile", {Handle}).IsError(), "double close should fail");
        CheckFiles(IO, Tree.Root, Buffer);

        Check(Call(IO, "OpenFile", {Value::String("unused"), Value::String("invalid")}).IsError(),
              "invalid mode should fail");
        Check(Call(IO, "Read", {Value{}, Value::Number(1)}).IsError(),
              "invalid handle should fail");
        Check(Library.GetModule().AsObject() == Stdio.AsObject(),
              "stdio import should preserve identity");
        Check(Member(Stdio, "unknown").IsError(), "unknown stdio member should fail");
        std::cout << "StdIo tests passed\n";
        return 0;
    } catch (const std::exception& Failure) {
        std::cerr << "StdIo tests failed: " << Failure.what() << '\n';
        return 1;
    }
}
