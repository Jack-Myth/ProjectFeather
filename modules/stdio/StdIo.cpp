#include "StdIo.h"
#include <Feather/NativeModule.h>
#include <Feather/ByteBuffer.h>

#include <algorithm>
#include <cmath>
#include <chrono>
#include <memory>
#include <system_error>
#ifdef _WIN32
#define NOMINMAX
#include <windows.h>
#include <direct.h>
#include <io.h>
#else
#include <unistd.h>
#endif
#include <cstdio>
#include <filesystem>
#include <functional>
#include <iomanip>
#include <iostream>
#include <iterator>
#include <limits>
#include <locale>
#include <sstream>
#include <unordered_map>
#include <utility>

namespace Feather {
namespace {


bool Integer(const Value& Input, std::uint64_t& Result, std::uint64_t Limit) {
    if (!Input.IsNumeric()) return false;
    double Number = Input.AsNumber();
    if (!std::isfinite(Number) || Number < 0 || Number > static_cast<double>(Limit) ||
        std::trunc(Number) != Number) return false;
    Result = static_cast<std::uint64_t>(Number);
    return true;
}

bool Offset(const Value& Input, std::int64_t& Result) {
    if (!Input.IsNumeric()) return false;
    double Number = Input.AsNumber();
    constexpr double MaxExact = 9007199254740991.0;
    if (!std::isfinite(Number) || Number < -MaxExact || Number > MaxExact ||
        std::trunc(Number) != Number) return false;
    Result = static_cast<std::int64_t>(Number);
    return true;
}

class FileHandle final : public NativeClassInstance {
public:
    FileHandle(NativeObjectType& Type, std::FILE* File, std::shared_ptr<void> Owner,
               std::string Path, std::string Mode, bool Readable, bool Writable)
        : NativeClassInstance(static_cast<NativeClassBase&>(Type)), File(File), Owner(std::move(Owner)), Path(std::move(Path)),
          Mode(std::move(Mode)), Readable(Readable), Writable(Writable) {}
    ~FileHandle() override { if (File) std::fclose(File); }
    ObjectType GetObjectType() const override { return ObjectType::Host; }
    bool OwnedBy(const std::shared_ptr<void>& Input) const { return Owner == Input; }
    std::FILE* Get() const { return File; }
    const std::string& GetPath() const { return Path; }
    const std::string& GetMode() const { return Mode; }
    bool CanRead() const { return Readable; }
    bool CanWrite() const { return Writable; }
    int Close() {
        auto* Closing = std::exchange(File, nullptr);
        return Closing ? std::fclose(Closing) : EOF;
    }
private:
    std::FILE* File;
    std::shared_ptr<void> Owner;
    std::string Path;
    std::string Mode;
    bool Readable;
    bool Writable;
};

FileHandle* Handle(std::span<const Value> A, const std::shared_ptr<void>& Owner) {
    if (A.empty() || A[0].GetType() != ValueType::Object || A[0].IsScriptObject()) return nullptr;
    auto* File = dynamic_cast<FileHandle*>(A[0].AsObject());
    return File && File->OwnedBy(Owner) && File->Get() ? File : nullptr;
}

namespace fs = std::filesystem;

fs::path FilePath(const std::string& Text) {
    if (Text.empty() || Text.find('\0') != std::string::npos) throw std::invalid_argument("invalid file path");
    return fs::path(std::u8string(Text.begin(), Text.end()));
}

std::string PathText(const fs::path& Path) {
    auto Bytes = Path.u8string();
    return {Bytes.begin(), Bytes.end()};
}

#ifdef _WIN32
// The standard path iterator treats a UNC server as the root name and its share
// as the first relative component. Keep the share anchored during ".." removal.
bool IsUncShare(const fs::path& Path) {
    const auto Root = Path.root_name().native();
    return Root.starts_with(L"\\\\") && Root != L"\\\\?" && Root != L"\\\\." && Path.has_relative_path();
}

bool SameVolumeName(const fs::path& A, const fs::path& B) {
    return CompareStringOrdinal(A.c_str(), -1, B.c_str(), -1, TRUE) == CSTR_EQUAL;
}
#endif

fs::path NormalizePath(fs::path Path) {
#ifdef _WIN32
    Path.make_preferred();
    if (IsUncShare(Path)) {
        auto Parts = Path.relative_path();
        auto It = Parts.begin();
        auto Share = Path.root_path() / *It;
        fs::path Tail = L"\\";
        for (++It; It != Parts.end(); ++It) Tail /= *It;
        auto Relative = Tail.lexically_normal().relative_path();
        return Relative.empty() ? Share : Share / Relative;
    }
#endif
    return Path.lexically_normal();
}

fs::path RelativePath(fs::path Target, fs::path Base) {
    Target = NormalizePath(std::move(Target));
    Base = NormalizePath(std::move(Base));
#ifdef _WIN32
    if (!SameVolumeName(Target.root_name(), Base.root_name())) return {};
    if (IsUncShare(Target) || IsUncShare(Base)) {
        auto A = Target.relative_path(), B = Base.relative_path();
        if (A.empty() || B.empty() || !SameVolumeName(*A.begin(), *B.begin())) return {};
        // Strip the volume and share before comparing the remaining components.
        fs::path TailA = L"\\", TailB = L"\\";
        for (auto It = std::next(A.begin()); It != A.end(); ++It) TailA /= *It;
        for (auto It = std::next(B.begin()); It != B.end(); ++It) TailB /= *It;
        return TailA.lexically_relative(TailB);
    }
    // lexically_relative compares drive letters case-sensitively.
    if (Target.has_root_name()) Target = Base.root_name() / (Target.has_root_directory()
        ? Target.root_directory() / Target.relative_path() : Target.relative_path());
#endif
    return Target.lexically_relative(Base);
}

std::FILE* Open(const fs::path& Name, const std::string& Mode) {
#ifdef _WIN32
    std::wstring WideMode(Mode.begin(), Mode.end());
    std::FILE* File = nullptr;
    _wfopen_s(&File, Name.c_str(), WideMode.c_str());
    return File;
#else
    return std::fopen(Name.c_str(), Mode.c_str());
#endif
}

Value ReadAll(NativeCallFrame& Frame, bool Text) {
    auto Path = FilePath(Frame.Argument(0).AsString());
    std::unique_ptr<std::FILE, decltype(&std::fclose)> File(Open(Path, "rb"), std::fclose);
    if (!File) return Value::Error("cannot open file for reading");
    std::string Bytes;
    char Chunk[16384];
    while (auto Count = std::fread(Chunk, 1, sizeof Chunk, File.get())) Bytes.append(Chunk, Count);
    if (std::ferror(File.get())) return Value::Error("file read failed");
    return Text ? Value::String(std::move(Bytes)) : ByteBufferLibrary(Frame.Machine()).Create(std::move(Bytes));
}

Value WriteAll(NativeCallFrame& Frame, bool Text) {
    const auto& Data = Frame.Argument(1);
    auto* Bytes = Text ? &Data.AsString() : ByteBufferData(Data);
    if (!Bytes) return Value::Error("expected ByteBuffer");
    auto Path = FilePath(Frame.Argument(0).AsString());
    auto* File = Open(Path, "wb");
    if (!File) return Value::Error("cannot open file for writing");
    auto Written = std::fwrite(Bytes->data(), 1, Bytes->size(), File);
    if (std::fclose(File) != 0 || Written != Bytes->size()) return Value::Error("file write failed");
    return Value::Bool(true);
}

Value Stat(NativeCallFrame& Frame) {
    auto Path = FilePath(Frame.Argument(0).AsString());
    auto Link = fs::symlink_status(Path);
    if (!fs::exists(Link)) return Value::Error("path does not exist");
    auto Target = fs::is_symlink(Link) ? fs::status(Path) : Link;
    auto Size = fs::is_regular_file(Target) ? fs::file_size(Path) : 0;
    Value Modified;
    if (fs::exists(Target)) {
        auto FileTime = fs::last_write_time(Path);
#if defined(__cpp_lib_chrono) && __cpp_lib_chrono >= 201907L
        auto Time = std::chrono::clock_cast<std::chrono::system_clock>(FileTime);
#else
        auto Time = fs::file_time_type::clock::to_sys(FileTime);
#endif
        Modified = Value::Number(std::chrono::duration<double>(Time.time_since_epoch()).count());
    }
    auto* Result = Frame.Machine().CreateScriptObject();
    Result->SetRaw(Value::String("Exists"), Value::Bool(true));
    Result->SetRaw(Value::String("IsFile"), Value::Bool(fs::is_regular_file(Target)));
    Result->SetRaw(Value::String("IsDirectory"), Value::Bool(fs::is_directory(Target)));
    Result->SetRaw(Value::String("IsSymlink"), Value::Bool(fs::is_symlink(Link)));
    Result->SetRaw(Value::String("Size"), Value::Number(static_cast<double>(Size)));
    Result->SetRaw(Value::String("ModifiedTime"), Modified);
    return Value::FromScript(Result);
}

int SeekFile(std::FILE* File, std::int64_t Offset, int Origin) {
#ifdef _WIN32
    return _fseeki64(File, Offset, Origin);
#else
    return fseeko(File, static_cast<off_t>(Offset), Origin);
#endif
}

std::int64_t TellFile(std::FILE* File) {
#ifdef _WIN32
    return _ftelli64(File);
#else
    return ftello(File);
#endif
}

std::pair<bool, bool> ModeAccess(std::string_view Mode) {
    bool Readable = Mode == "r" || Mode == "r+" || Mode == "w+" || Mode == "a+";
    bool Writable = Mode == "w" || Mode == "a" || Mode == "r+" || Mode == "w+" || Mode == "a+";
    return {Readable, Writable};
}

class FileHandleType final : public NativeClassBase {
public:
    using NativeClassBase::NativeClassBase;
    std::shared_ptr<FileHandle> Create(std::FILE* File, std::shared_ptr<void> Owner, std::string Path, std::string Mode,
                                       bool Readable, bool Writable) {
        return CreateObject<FileHandle>(File, std::move(Owner), std::move(Path), std::move(Mode), Readable, Writable);
    }
};

std::string Display(const Value& Input) {
    switch (Input.GetType()) {
    case ValueType::Null: return "null";
    case ValueType::Bool: return Input.AsBool() ? "true" : "false";
    case ValueType::String: return Input.AsString();
    case ValueType::Byte: return std::to_string(Input.AsByte());
    case ValueType::Number: {
        std::ostringstream Text;
        Text.imbue(std::locale::classic());
        Text << std::setprecision(std::numeric_limits<double>::max_digits10) << Input.AsNumber();
        return Text.str();
    }
    case ValueType::Object: throw std::invalid_argument("Console cannot print an object");
    }
    throw std::invalid_argument("unknown value type");
}

} // namespace

struct Streams {
    std::istream* Input;
    std::ostream* Output;
};

void InitStdIo(Vm& Machine, std::istream& Input, std::ostream& Output) {
    Machine.ModuleState(StdIoModuleGuid) = std::make_shared<Streams>(Streams{&Input, &Output});
}

void ExportStdIo(NativeRegistry& Registry) {
    using T = NativeValueType;
    struct Console {};
    struct IO {};
    auto ConsoleType = Registry.Class<Console>("Console");
    auto IOType = Registry.Class<IO>("IO");
    auto File = Registry.ResourceClass<FileHandleType>("FileHandle");
    ConsoleType.StaticMethod("Print", {T::Void, {{"value", T::Dynamic}}}, [](NativeCallFrame& Frame) {
        auto A = Frame.Arguments();
        auto State = std::any_cast<std::shared_ptr<Streams>>(Frame.Machine().ModuleState(StdIoModuleGuid));
        if (A.size() != 1) return Value::Error("Console.Print expects one value");
        *State->Output << Display(A[0]);
        State->Output->flush();
        return *State->Output ? Value{} : Value::Error("console output failed");
    });
    ConsoleType.StaticMethod("PrintLine", {T::Void, {{"value", T::Dynamic}}}, [](NativeCallFrame& Frame) {
        auto A = Frame.Arguments();
        auto State = std::any_cast<std::shared_ptr<Streams>>(Frame.Machine().ModuleState(StdIoModuleGuid));
        if (A.size() != 1) return Value::Error("Console.PrintLine expects one value");
        *State->Output << Display(A[0]) << '\n';
        State->Output->flush();
        return *State->Output ? Value{} : Value::Error("console output failed");
    });
    for (bool Line : {false, true}) {
        ConsoleType.StaticMethod(Line ? "PrintErrorLine" : "PrintError", {T::Void, {{"value", T::Dynamic}}}, [Line](NativeCallFrame& Frame) {
            std::cerr << Display(Frame.Argument(0));
            if (Line) std::cerr.put('\n');
            std::cerr.flush();
            return std::cerr ? Value{} : Value::Error("console error output failed");
        });
    }
    ConsoleType.StaticMethod("InputLine", {T::Unspecified, {}}, [](NativeCallFrame& Frame) {
        auto A = Frame.Arguments();
        auto State = std::any_cast<std::shared_ptr<Streams>>(Frame.Machine().ModuleState(StdIoModuleGuid));
        if (!A.empty()) return Value::Error("Console.InputLine expects no arguments");
        std::string Line;
        if (!std::getline(*State->Input, Line))
            return State->Input->eof() ? Value{} : Value::Error("console input failed");
        try { return Value::String(std::move(Line)); }
        catch (const std::invalid_argument&) { return Value::Error("console input is not valid UTF-8"); }
    });
    IOType.StaticMethod("OpenFile", {File, {{"path", T::String}, {"mode", T::String}}}, [](NativeCallFrame& Frame) {
        auto A = Frame.Arguments();
        auto Owner = std::any_cast<std::shared_ptr<Streams>>(Frame.Machine().ModuleState(StdIoModuleGuid));
        auto* Files = static_cast<FileHandleType*>(Frame.Machine().FindNativeObjectType({StdIoModuleGuid, "FileHandle"}));
        if (A.size() != 2 || A[0].GetType() != ValueType::String || A[1].GetType() != ValueType::String)
            return Value::Error("IO.OpenFile expects path and mode strings");
        const auto& Mode = A[1].AsString();
        auto [Readable, Writable] = ModeAccess(Mode);
        if (!Readable && !Writable) return Value::Error("invalid file mode");
        auto Path = fs::absolute(FilePath(A[0].AsString())).lexically_normal();
        std::FILE* File = Open(Path, Mode + "b");
        if (!File) return Value::Error("cannot open file");
        return Value::FromObject(Files->Create(
            File, Owner, PathText(Path), Mode, Readable, Writable));
    });
    const NativeParameter Path{"path", T::String}, Source{"source", T::String}, Destination{"destination", T::String};
    struct Paths {};
    auto PathsType = Registry.Class<Paths>("Paths");
    PathsType.StaticMethod("Join", {T::String, {{"first", T::String}, {"second", T::String}}, NativeParameter{"parts", T::String}}, [](NativeCallFrame& Frame) {
        fs::path Result;
        for (const auto& Part : Frame.Arguments()) Result /= FilePath(Part.AsString());
        return Value::String(PathText(Result.make_preferred()));
    });
    PathsType.StaticMethod("Normalize", {T::String, {Path}}, [](NativeCallFrame& Frame) {
        return Value::String(PathText(NormalizePath(FilePath(Frame.Argument(0).AsString()))));
    });
    PathsType.StaticMethod("Parent", {T::String, {Path}}, [](NativeCallFrame& Frame) {
        return Value::String(PathText(FilePath(Frame.Argument(0).AsString()).parent_path()));
    });
    PathsType.StaticMethod("FileName", {T::String, {Path}}, [](NativeCallFrame& Frame) {
        return Value::String(PathText(FilePath(Frame.Argument(0).AsString()).filename()));
    });
    PathsType.StaticMethod("Stem", {T::String, {Path}}, [](NativeCallFrame& Frame) {
        return Value::String(PathText(FilePath(Frame.Argument(0).AsString()).stem()));
    });
    PathsType.StaticMethod("Extension", {T::String, {Path}}, [](NativeCallFrame& Frame) {
        return Value::String(PathText(FilePath(Frame.Argument(0).AsString()).extension()));
    });
    PathsType.StaticMethod("IsAbsolute", {T::Bool, {Path}}, [](NativeCallFrame& Frame) {
        return Value::Bool(FilePath(Frame.Argument(0).AsString()).is_absolute());
    });
    PathsType.StaticMethod("Relative", {T::String, {Path, {"base", T::String}}}, [](NativeCallFrame& Frame) {
        auto Relative = RelativePath(FilePath(Frame.Argument(0).AsString()), FilePath(Frame.Argument(1).AsString()));
        if (Relative.empty()) return Value::Error("paths have incompatible roots");
        return Value::String(PathText(Relative));
    });
    PathsType.StaticMethod("RealPath", {T::String, {Path}}, [](NativeCallFrame& Frame) {
        return Value::String(PathText(fs::canonical(FilePath(Frame.Argument(0).AsString()))));
    });
    for (bool Text : {false, true}) {
        IOType.StaticMethod(Text ? "ReadAllText" : "ReadAllBytes", {Text ? T::String : T::Buffer, {Path}},
            [Text](NativeCallFrame& Frame) { return ReadAll(Frame, Text); });
        IOType.StaticMethod(Text ? "WriteAllText" : "WriteAllBytes", {T::Bool, {Path, {Text ? "text" : "buffer", Text ? T::String : T::Buffer}}},
            [Text](NativeCallFrame& Frame) { return WriteAll(Frame, Text); });
    }
    IOType.StaticMethod("Exists", {T::Bool, {Path}}, [](NativeCallFrame& Frame) {
        return Value::Bool(fs::exists(fs::symlink_status(FilePath(Frame.Argument(0).AsString()))));
    });
    IOType.StaticMethod("Stat", {T::Unspecified, {Path}}, Stat);
    IOType.StaticMethod("ListDir", {T::Unspecified, {Path}}, [](NativeCallFrame& Frame) {
        auto* Names = Frame.Machine().CreateArray();
        for (const auto& Entry : fs::directory_iterator(FilePath(Frame.Argument(0).AsString())))
            Names->AppendArray(Value::String(PathText(Entry.path().filename())));
        return Value::FromScript(Names);
    });
    IOType.StaticMethod("TempDir", {T::String, {}}, [](NativeCallFrame&) {
        return Value::String(PathText(fs::temp_directory_path()));
    });
    IOType.StaticMethod("CreateDirectories", {T::Bool, {Path}}, [](NativeCallFrame& Frame) {
        fs::create_directories(FilePath(Frame.Argument(0).AsString()));
        return Value::Bool(true);
    });
    IOType.StaticMethod("CopyFile", {T::Bool, {Source, Destination, {"overwrite", T::Bool, Value::Bool(false)}}}, [](NativeCallFrame& Frame) {
        auto Options = Frame.ArgumentOrDefault(2).AsBool() ? fs::copy_options::overwrite_existing : fs::copy_options::none;
        return Value::Bool(fs::copy_file(FilePath(Frame.Argument(0).AsString()), FilePath(Frame.Argument(1).AsString()), Options));
    });
    IOType.StaticMethod("Rename", {T::Bool, {Source, Destination}}, [](NativeCallFrame& Frame) {
        fs::rename(FilePath(Frame.Argument(0).AsString()), FilePath(Frame.Argument(1).AsString()));
        return Value::Bool(true);
    });
    for (bool Directory : {false, true}) {
        IOType.StaticMethod(Directory ? "RemoveDirectory" : "RemoveFile", {T::Bool, {Path}}, [Directory](NativeCallFrame& Frame) {
            auto Name = FilePath(Frame.Argument(0).AsString());
#ifdef _WIN32
            int Result = Directory ? _wrmdir(Name.c_str()) : _wunlink(Name.c_str());
#else
            int Result = Directory ? ::rmdir(Name.c_str()) : ::unlink(Name.c_str());
#endif
            return Result == 0 ? Value::Bool(true) : Value::Error("path removal failed");
        });
    }
    IOType.StaticMethod("RemoveAll", {T::Bool, {Path}}, [](NativeCallFrame& Frame) {
        return Value::Bool(fs::remove_all(FilePath(Frame.Argument(0).AsString())) != 0);
    });
    IOType.StaticMethod("Flush", {T::Bool, {{"handle", File}}}, [](NativeCallFrame& Frame) {
        auto Owner = std::any_cast<std::shared_ptr<Streams>>(Frame.Machine().ModuleState(StdIoModuleGuid));
        auto* File = Handle(Frame.Arguments(), Owner);
        if (!File || !File->CanWrite()) return Value::Error("expected writable file handle");
        return std::fflush(File->Get()) == 0 ? Value::Bool(true) : Value::Error("file flush failed");
    });
    IOType.StaticMethod("ReadLine", {T::Unspecified, {{"handle", File}}}, [](NativeCallFrame& Frame) {
        auto Owner = std::any_cast<std::shared_ptr<Streams>>(Frame.Machine().ModuleState(StdIoModuleGuid));
        auto* File = Handle(Frame.Arguments(), Owner);
        if (!File || !File->CanRead()) return Value::Error("expected readable file handle");
        std::string Line;
        for (int C; (C = std::fgetc(File->Get())) != EOF;) {
            if (C == '\n') {
                if (Line.ends_with('\r')) Line.pop_back();
                return Value::String(std::move(Line));
            }
            Line.push_back(static_cast<char>(C));
        }
        if (std::ferror(File->Get())) return Value::Error("file read failed");
        return Line.empty() ? Value{} : Value::String(std::move(Line));
    });
    IOType.StaticMethod("CloseFile", {T::Bool, {{"handle", File}}}, [](NativeCallFrame& Frame) {
        auto A = Frame.Arguments();
        auto Owner = std::any_cast<std::shared_ptr<Streams>>(Frame.Machine().ModuleState(StdIoModuleGuid));
        if (A.size() != 1) return Value::Error("IO.CloseFile expects one handle");
        auto* File = Handle(A, Owner);
        if (!File) return Value::Error("invalid or closed file handle");
        return File->Close() == 0 ? Value::Bool(true) : Value::Error("file close failed");
    });
    IOType.StaticMethod("Tell", {T::Number, {{"handle", File}}}, [](NativeCallFrame& Frame) {
        auto A = Frame.Arguments();
        auto Owner = std::any_cast<std::shared_ptr<Streams>>(Frame.Machine().ModuleState(StdIoModuleGuid));
        if (A.size() != 1) return Value::Error("IO.Tell expects one handle");
        auto* File = Handle(A, Owner);
        if (!File) return Value::Error("invalid or closed file handle");
        auto Position = TellFile(File->Get());
        return Position < 0 || Position > 9007199254740991LL ? Value::Error("file position unavailable")
            : Value::Number(static_cast<double>(Position));
    });
    IOType.StaticMethod("Seek", {T::Number, {{"handle", File}, {"offset", T::Number}, {"origin", T::String}}}, [](NativeCallFrame& Frame) {
        auto A = Frame.Arguments();
        auto Owner = std::any_cast<std::shared_ptr<Streams>>(Frame.Machine().ModuleState(StdIoModuleGuid));
        std::int64_t Distance = 0;
        if (A.size() != 3 || !Offset(A[1], Distance) || A[2].GetType() != ValueType::String)
            return Value::Error("IO.Seek expects handle, integer offset, and origin");
        auto* File = Handle(A, Owner);
        if (!File) return Value::Error("invalid or closed file handle");
        const auto& Origin = A[2].AsString();
        int Base = Origin == "start" ? SEEK_SET : Origin == "current" ? SEEK_CUR :
                   Origin == "end" ? SEEK_END : -1;
        if (Base < 0) return Value::Error("invalid seek origin");
        if (SeekFile(File->Get(), Distance, Base) != 0) return Value::Error("file seek failed");
        auto Position = TellFile(File->Get());
        return Position < 0 || Position > 9007199254740991LL ? Value::Error("file position unavailable")
            : Value::Number(static_cast<double>(Position));
    });
    IOType.StaticMethod("Read", {T::Buffer, {{"handle", File}, {"count", T::Number}}}, [](NativeCallFrame& Frame) {
        auto A = Frame.Arguments();
        auto Owner = std::any_cast<std::shared_ptr<Streams>>(Frame.Machine().ModuleState(StdIoModuleGuid));
        ByteBufferLibrary Buffers(Frame.Machine());
        constexpr std::uint64_t MaxRead = 16 * 1024 * 1024;
        std::uint64_t Count = 0;
        if (A.size() != 2 || !Integer(A[1], Count, MaxRead))
            return Value::Error("IO.Read expects handle and byte count (at most 16 MiB)");
        auto* File = Handle(A, Owner);
        if (!File || !File->CanRead()) return Value::Error("invalid, closed, or unreadable file handle");
        std::string Bytes(static_cast<std::size_t>(Count), '\0');
        auto ReadCount = std::fread(Bytes.data(), 1, Bytes.size(), File->Get());
        if (std::ferror(File->Get())) return Value::Error("file read failed");
        Bytes.resize(ReadCount);
        return Buffers.Create(std::move(Bytes));
    });
    IOType.StaticMethod("Write", {T::Number, {{"handle", File}, {"data", T::Dynamic}}}, [](NativeCallFrame& Frame) {
        auto A = Frame.Arguments();
        auto Owner = std::any_cast<std::shared_ptr<Streams>>(Frame.Machine().ModuleState(StdIoModuleGuid));
        if (A.size() != 2) return Value::Error("IO.Write expects handle and byte, string or ByteBuffer");
        auto* File = Handle(A, Owner);
        if (!File || !File->CanWrite()) return Value::Error("invalid, closed, or unwritable file handle");
        std::string SingleByte;
        const std::string* Bytes = nullptr;
        if (A[1].GetType() == ValueType::Byte) {
            SingleByte.assign(1, static_cast<char>(A[1].AsByte()));
            Bytes = &SingleByte;
        }
        if (A[1].GetType() == ValueType::String) Bytes = &A[1].AsString();
        else if (A[1].GetType() == ValueType::Object && !A[1].IsScriptObject()) {
            Bytes = ByteBufferData(A[1]);
        }
        if (!Bytes) return Value::Error("IO.Write expects a byte, string or ByteBuffer");
        auto Written = std::fwrite(Bytes->data(), 1, Bytes->size(), File->Get());
        if (Written != Bytes->size()) return Value::Error("file write failed");
        return Value::Number(static_cast<double>(Written));
    });
}

StdIoLibrary::StdIoLibrary(Vm& Machine, std::istream& Input, std::ostream& Output) {
    NativeRegistry Registry(StdIoModuleGuid, "stdio");
    ExportStdIo(Registry);
    ModuleObject = Registry.Install(Machine);
    InitStdIo(Machine, Input, Output);
}
StdIoLibrary::~StdIoLibrary() = default;
Value StdIoLibrary::GetModule() const { return ModuleObject; }
} // namespace Feather
