// stdio 原生模块核心实现：提供 Console 控制台输入输出、IO 文件系统操作、FileHandle、ByteBufferView 与 Paths 路径工具。
#include "StdIo.h"
#include <Feather/NativeModule.h>
#include <Feather/ByteBuffer.h>

#include <algorithm>
#include <array>
#include <bit>
#include <cstring>
#include <Feather/Config.h>
#ifdef FEATHER_ENABLE_FFI
#include <Feather/Ffi.h>
#endif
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
#include <iomanip>
#include <iostream>
#include <iterator>
#include <limits>
#include <locale>
#include <sstream>
#include <type_traits>
#include <utility>

namespace Feather
{
namespace
{

bool Integer(const Value& Input, std::uint64_t& Result, std::uint64_t Limit)
{
    if (!Input.IsNumeric())
        return false;
    double Number = Input.AsNumber();
    if (!std::isfinite(Number) || Number < 0 || Number > static_cast<double>(Limit) || std::trunc(Number) != Number)
        return false;
    Result = static_cast<std::uint64_t>(Number);
    return true;
}

bool Offset(const Value& Input, std::int64_t& Result)
{
    if (!Input.IsNumeric())
        return false;
    double Number = Input.AsNumber();
    constexpr double MaxExact = 9007199254740991.0;
    if (!std::isfinite(Number) || Number < -MaxExact || Number > MaxExact || std::trunc(Number) != Number)
        return false;
    Result = static_cast<std::int64_t>(Number);
    return true;
}

namespace fs = std::filesystem;

fs::path FilePath(const std::string& Text)
{
    if (Text.empty() || Text.find('\0') != std::string::npos)
        throw std::invalid_argument("invalid file path");
    return fs::path(std::u8string(Text.begin(), Text.end()));
}

std::string PathText(const fs::path& Path)
{
    auto Bytes = Path.u8string();
    return {Bytes.begin(), Bytes.end()};
}

#ifdef _WIN32
// 标准路径迭代器将 UNC 服务器视为根名、共享名视为首个相对段；规范化 ".." 时需锚定共享名防止越界。
bool IsUncShare(const fs::path& Path)
{
    const auto Root = Path.root_name().native();
    return Root.starts_with(L"\\\\") && Root != L"\\\\?" && Root != L"\\\\." && Path.has_relative_path();
}

bool SameVolumeName(const fs::path& A, const fs::path& B)
{
    return CompareStringOrdinal(A.c_str(), -1, B.c_str(), -1, TRUE) == CSTR_EQUAL;
}
#endif

fs::path NormalizePath(fs::path Path)
{
#ifdef _WIN32
    Path.make_preferred();
    if (IsUncShare(Path))
    {
        auto Parts = Path.relative_path();
        auto It = Parts.begin();
        auto Share = Path.root_path() / *It;
        fs::path Tail = L"\\";
        for (++It; It != Parts.end(); ++It)
            Tail /= *It;
        auto Relative = Tail.lexically_normal().relative_path();
        return Relative.empty() ? Share : Share / Relative;
    }
#endif
    return Path.lexically_normal();
}

fs::path RelativePath(fs::path Target, fs::path Base)
{
    Target = NormalizePath(std::move(Target));
    Base = NormalizePath(std::move(Base));
#ifdef _WIN32
    if (!SameVolumeName(Target.root_name(), Base.root_name()))
        return {};
    if (IsUncShare(Target) || IsUncShare(Base))
    {
        auto A = Target.relative_path(), B = Base.relative_path();
        if (A.empty() || B.empty() || !SameVolumeName(*A.begin(), *B.begin()))
            return {};
        // 剥离卷名与共享名后再对剩余路径段计算相对路径。
        fs::path TailA = L"\\", TailB = L"\\";
        for (auto It = std::next(A.begin()); It != A.end(); ++It)
            TailA /= *It;
        for (auto It = std::next(B.begin()); It != B.end(); ++It)
            TailB /= *It;
        return TailA.lexically_relative(TailB);
    }
    // lexically_relative 对盘符大小写敏感，先统一为 Base 的盘符。
    if (Target.has_root_name())
        Target = Base.root_name() / (Target.has_root_directory() ? Target.root_directory() / Target.relative_path()
                                                                 : Target.relative_path());
#endif
    return Target.lexically_relative(Base);
}

std::FILE* Open(const fs::path& Name, const std::string& Mode)
{
#ifdef _WIN32
    std::wstring WideMode(Mode.begin(), Mode.end());
    std::FILE* File = nullptr;
    _wfopen_s(&File, Name.c_str(), WideMode.c_str());
    return File;
#else
    return std::fopen(Name.c_str(), Mode.c_str());
#endif
}

Value ReadAll(NativeCallFrame& Frame, bool Text)
{
    auto Path = FilePath(Frame.Argument(0).AsString());
    std::unique_ptr<std::FILE, decltype(&std::fclose)> File(Open(Path, "rb"), std::fclose);
    if (!File)
        return Value::Error("cannot open file for reading");
    std::string Bytes;
    char Chunk[16384];
    while (auto Count = std::fread(Chunk, 1, sizeof Chunk, File.get()))
        Bytes.append(Chunk, Count);
    if (std::ferror(File.get()))
        return Value::Error("file read failed");
    return Text ? Value::String(std::move(Bytes)) : ByteBufferLibrary(Frame.Machine()).Create(std::move(Bytes));
}

Value WriteAll(NativeCallFrame& Frame, bool Text)
{
    const auto& Data = Frame.Argument(1);
    auto* Bytes = Text ? &Data.AsString() : ByteBufferData(Data);
    if (!Bytes)
        return Value::Error("expected ByteBuffer");
    auto Path = FilePath(Frame.Argument(0).AsString());
    auto* File = Open(Path, "wb");
    if (!File)
        return Value::Error("cannot open file for writing");
    auto Written = std::fwrite(Bytes->data(), 1, Bytes->size(), File);
    if (std::fclose(File) != 0 || Written != Bytes->size())
        return Value::Error("file write failed");
    return Value::Bool(true);
}

struct FileStat
{
    bool IsFile, IsDirectory, IsSymlink;
    double Size;
    Value ModifiedTime;
};

Value Stat(NativeCallFrame& Frame, NativeRegistry::ClassKey<FileStat> Key)
{
    auto Path = FilePath(Frame.Argument(0).AsString());
    auto Link = fs::symlink_status(Path);
    if (!fs::exists(Link))
        return Value::Error("path does not exist");
    auto Target = fs::is_symlink(Link) ? fs::status(Path) : Link;
    auto Size = fs::is_regular_file(Target) ? fs::file_size(Path) : 0;
    Value Modified;
    if (fs::exists(Target))
    {
        auto FileTime = fs::last_write_time(Path);
#if defined(__cpp_lib_chrono) && __cpp_lib_chrono >= 201907L
        auto Time = std::chrono::clock_cast<std::chrono::system_clock>(FileTime);
#else
        auto Time = fs::file_time_type::clock::to_sys(FileTime);
#endif
        Modified = Value::Number(std::chrono::duration<double>(Time.time_since_epoch()).count());
    }
    return Key.In(Frame.Machine())
        .New(FileStat{fs::is_regular_file(Target), fs::is_directory(Target), fs::is_symlink(Link),
                      static_cast<double>(Size), Modified});
}

int SeekFile(std::FILE* File, std::int64_t Offset, int Origin)
{
#ifdef _WIN32
    return _fseeki64(File, Offset, Origin);
#else
    return fseeko(File, static_cast<off_t>(Offset), Origin);
#endif
}

std::int64_t TellFile(std::FILE* File)
{
#ifdef _WIN32
    return _ftelli64(File);
#else
    return ftello(File);
#endif
}

std::pair<bool, bool> ModeAccess(std::string_view Mode)
{
    bool Readable = Mode == "r" || Mode == "r+" || Mode == "w+" || Mode == "a+";
    bool Writable = Mode == "w" || Mode == "a" || Mode == "r+" || Mode == "w+" || Mode == "a+";
    return {Readable, Writable};
}

// ByteBuffer 的结构化二进制视图，支持按指定字节序（默认小端）读写定宽数值及可选 FFI 指针。
struct BinaryView
{
    Value Buffer;
    bool LittleEndian = true;

    ByteBufferView& Storage() const
    {
        return static_cast<ByteBufferView&>(*Buffer.AsNativeObject());
    }

    template <class T> size_t Index(double Offset) const
    {
        auto Size = Storage().Data().size();
        if (sizeof(T) > Size || !(Offset >= 0 && Offset <= Size - sizeof(T) && std::trunc(Offset) == Offset))
            throw std::out_of_range("ByteBufferView offset out of bounds");
        return static_cast<size_t>(Offset);
    }

    template <class T> void Order(std::array<char, sizeof(T)>& Bytes) const
    {
        if (LittleEndian != (std::endian::native == std::endian::little))
            std::ranges::reverse(Bytes);
    }

    template <class T> double Read(double Offset) const
    {
        std::array<char, sizeof(T)> Bytes;
        std::memcpy(Bytes.data(), Storage().Data().data() + Index<T>(Offset), sizeof(T));
        Order<T>(Bytes);
        auto N = std::bit_cast<T>(Bytes);
        if constexpr (std::is_integral_v<T> && sizeof(T) > 4)
            if (N < -9007199254740991LL || N > 9007199254740991LL)
                throw std::out_of_range("IntPtr outside safe integer range");
        return static_cast<double>(N);
    }

    template <class T> void Write(double Offset, double N)
    {
        auto Start = Index<T>(Offset);
        if constexpr (std::is_integral_v<T>)
        {
            if (!(std::trunc(N) == N && std::abs(N) <= 9007199254740991.0 && N >= std::numeric_limits<T>::lowest() &&
                  N <= std::numeric_limits<T>::max()))
                throw std::out_of_range("integer outside field range");
        }
        else if (std::isfinite(N) && std::abs(N) > std::numeric_limits<T>::max())
            throw std::out_of_range("floating point value outside field range");
        auto Bytes = std::bit_cast<std::array<char, sizeof(T)>>(static_cast<T>(N));
        Order<T>(Bytes);
        std::memcpy(Storage().WriteRange(Start, sizeof(T)).data(), Bytes.data(), sizeof(T));
    }

    template <class T> bool TryRead(double Offset, double& Out) const noexcept
    {
        const auto& Data = Storage().Data();
        const auto Size = Data.size();
        if (sizeof(T) > Size || !(Offset >= 0 && Offset <= Size - sizeof(T) && std::trunc(Offset) == Offset))
            return false;
        std::array<char, sizeof(T)> Bytes;
        std::memcpy(Bytes.data(), Data.data() + static_cast<size_t>(Offset), sizeof(T));
        Order<T>(Bytes);
        auto N = std::bit_cast<T>(Bytes);
        if constexpr (std::is_integral_v<T> && sizeof(T) > 4)
            if (N < -9007199254740991LL || N > 9007199254740991LL)
                return false;
        Out = static_cast<double>(N);
        return true;
    }

    template <class T> bool TryWrite(double Offset, double N) noexcept
    {
        auto& Buf = Storage();
        const auto Size = Buf.Data().size();
        if (sizeof(T) > Size || !(Offset >= 0 && Offset <= Size - sizeof(T) && std::trunc(Offset) == Offset))
            return false;
        if constexpr (std::is_integral_v<T>)
        {
            if (!(std::trunc(N) == N && std::abs(N) <= 9007199254740991.0 && N >= std::numeric_limits<T>::lowest() &&
                  N <= std::numeric_limits<T>::max()))
                return false;
        }
        else if (std::isfinite(N) && std::abs(N) > std::numeric_limits<T>::max())
            return false;
        auto Bytes = std::bit_cast<std::array<char, sizeof(T)>>(static_cast<T>(N));
        Order<T>(Bytes);
        try
        {
            std::memcpy(Buf.WriteRange(static_cast<size_t>(Offset), sizeof(T)).data(), Bytes.data(), sizeof(T));
            return true;
        }
        catch (...)
        {
            return false;
        }
    }
};

template <class Field> bool RawViewRead(Vm&, const VmValue* Args, std::size_t Count, VmValue& Out) noexcept
{
    if (Count != 2 || !Args[1].IsNumber())
        return false;
    auto* V = NativeClass<BinaryView>::FastGet(Args[0]);
    if (!V)
        return false;
    double Result = 0;
    if (!V->TryRead<Field>(Args[1].AsNumber(), Result))
        return false;
    Out = VmValue::FromNumber(Result);
    return true;
}

template <class Field> bool RawViewWrite(Vm&, const VmValue* Args, std::size_t Count, VmValue& Out) noexcept
{
    if (Count != 3 || !Args[1].IsNumber() || !Args[2].IsNumber())
        return false;
    auto* V = NativeClass<BinaryView>::FastGet(Args[0]);
    if (!V || !V->TryWrite<Field>(Args[1].AsNumber(), Args[2].AsNumber()))
        return false;
    Out = VmValue::Null();
    return true;
}

// 封装 C FILE* 流并跟踪读写模式，提供文本/二进制读写、64 位随机定位及安全关闭。
struct FileHandle
{
    std::unique_ptr<std::FILE, decltype(&std::fclose)> File;
    bool Readable, Writable;

    std::FILE* OpenStream() const
    {
        if (!File)
            throw std::invalid_argument("closed file handle");
        return File.get();
    }

    std::FILE* Reader() const
    {
        if (!Readable)
            throw std::invalid_argument("expected readable file handle");
        return OpenStream();
    }

    double Write(std::string_view Bytes)
    {
        if (!Writable)
            throw std::invalid_argument("expected writable file handle");
        auto Count = std::fwrite(Bytes.data(), 1, Bytes.size(), OpenStream());
        if (Count != Bytes.size())
            throw std::runtime_error("file write failed");
        return static_cast<double>(Count);
    }

    bool IsOpen() const
    {
        return bool(File);
    }

    bool Close()
    {
        OpenStream();
        if (std::fclose(File.release()) != 0)
            throw std::runtime_error("file close failed");
        return true;
    }

    bool Flush()
    {
        if (!Writable || std::fflush(OpenStream()) != 0)
            throw std::runtime_error("file flush failed");
        return true;
    }

    bool IsEof() const
    {
        auto* Stream = Reader();
        int C = std::fgetc(Stream);
        if (C == EOF)
        {
            if (std::ferror(Stream))
                throw std::runtime_error("file read failed");
            return true;
        }
        if (std::ungetc(C, Stream) == EOF)
            throw std::runtime_error("file peek failed");
        return false;
    }

    std::string ReadLine() const
    {
        auto* Stream = Reader();
        std::string Line;
        for (int C; (C = std::fgetc(Stream)) != EOF;)
        {
            if (C == '\n')
            {
                if (Line.ends_with('\r'))
                    Line.pop_back();
                return Line;
            }
            Line.push_back(static_cast<char>(C));
        }
        if (std::ferror(Stream))
            throw std::runtime_error("file read failed");
        if (Line.empty())
            throw std::runtime_error("end of file");
        return Line;
    }

    double Tell() const
    {
        auto Position = TellFile(OpenStream());
        if (Position < 0 || Position > 9007199254740991LL)
            throw std::runtime_error("file position unavailable");
        return static_cast<double>(Position);
    }

    double Seek(double Distance, const std::string& Origin)
    {
        std::int64_t Position;
        if (!Offset(Value::Number(Distance), Position))
            throw std::invalid_argument("invalid seek offset");
        int Base = Origin == "start" ? SEEK_SET : Origin == "current" ? SEEK_CUR : Origin == "end" ? SEEK_END : -1;
        if (Base < 0)
            throw std::invalid_argument("invalid seek origin");
        if (SeekFile(OpenStream(), Position, Base) != 0)
            throw std::runtime_error("file seek failed");
        return Tell();
    }

    double WriteText(const std::string& Text)
    {
        return Write(Text);
    }

    double WriteByte(uint8_t Byte)
    {
        char C = static_cast<char>(Byte);
        return Write({&C, 1});
    }
};

std::string Display(const Value& Input)
{
    switch (Input.GetType())
    {
    case ValueType::Null:
        return "null";
    case ValueType::Bool:
        return Input.AsBool() ? "true" : "false";
    case ValueType::String:
        return Input.AsString();
    case ValueType::Byte:
        return std::to_string(Input.AsByte());
    case ValueType::Number:
    {
        std::ostringstream Text;
        Text.imbue(std::locale::classic());
        Text << std::setprecision(std::numeric_limits<double>::max_digits10) << Input.AsNumber();
        return Text.str();
    }
    case ValueType::Object:
        throw std::invalid_argument("Console cannot print an object");
    }
    throw std::invalid_argument("unknown value type");
}

} // namespace

struct Streams
{
    std::istream* Input;
    std::ostream* Output;
};

void InitStdIo(Vm& Machine, std::istream& Input, std::ostream& Output)
{
    Machine.ModuleState(StdIoModuleGuid) = std::make_shared<Streams>(Streams{&Input, &Output});
}

// 向脚本注册 Console、IO、FileStat、FileHandle、ByteBufferView 与 Paths 原生类型及方法。
void ExportStdIo(NativeRegistry& Registry)
{
    using T = NativeValueType;

    struct Console
    {
    };

    struct IO
    {
    };

    auto ConsoleType = Registry.Class<Console>("Console");
    auto IOType = Registry.Class<IO>("IO");
    auto Info = IOType.Class<FileStat>("FileStat");
    Info.Property("Exists", T::Bool, [](const FileStat&) { return Value::Bool(true); });
    Info.Property("IsFile", T::Bool, [](const FileStat& S) { return Value::Bool(S.IsFile); });
    Info.Property("IsDirectory", T::Bool, [](const FileStat& S) { return Value::Bool(S.IsDirectory); });
    Info.Property("IsSymlink", T::Bool, [](const FileStat& S) { return Value::Bool(S.IsSymlink); });
    Info.Property("Size", T::Number, [](const FileStat& S) { return Value::Number(S.Size); });
    Info.Property("ModifiedTime", T::Dynamic, [](const FileStat& S) { return S.ModifiedTime; });
    auto File = IOType.Class<FileHandle>("FileHandle");
    ConsoleType.StaticMethod("Print", {T::Void, {{"value", T::Dynamic}}},
                             [](NativeCallFrame& Frame)
                             {
                                 auto A = Frame.Arguments();
                                 auto State = std::any_cast<std::shared_ptr<Streams>>(
                                     Frame.Machine().ModuleState(StdIoModuleGuid));
                                 if (A.size() != 1)
                                     return Value::Error("Console.Print expects one value");
                                 *State->Output << Display(A[0]);
                                 State->Output->flush();
                                 return *State->Output ? Value{} : Value::Error("console output failed");
                             });
    ConsoleType.StaticMethod("PrintLine", {T::Void, {{"value", T::Dynamic}}},
                             [](NativeCallFrame& Frame)
                             {
                                 auto A = Frame.Arguments();
                                 auto State = std::any_cast<std::shared_ptr<Streams>>(
                                     Frame.Machine().ModuleState(StdIoModuleGuid));
                                 if (A.size() != 1)
                                     return Value::Error("Console.PrintLine expects one value");
                                 *State->Output << Display(A[0]) << '\n';
                                 State->Output->flush();
                                 return *State->Output ? Value{} : Value::Error("console output failed");
                             });
    for (bool Line : {false, true})
    {
        ConsoleType.StaticMethod(Line ? "PrintErrorLine" : "PrintError", {T::Void, {{"value", T::Dynamic}}},
                                 [Line](NativeCallFrame& Frame)
                                 {
                                     std::cerr << Display(Frame.Argument(0));
                                     if (Line)
                                         std::cerr.put('\n');
                                     std::cerr.flush();
                                     return std::cerr ? Value{} : Value::Error("console error output failed");
                                 });
    }
    ConsoleType.StaticMethod(
        "InputLine", {T::String, {}},
        [](NativeCallFrame& Frame)
        {
            auto A = Frame.Arguments();
            auto State = std::any_cast<std::shared_ptr<Streams>>(Frame.Machine().ModuleState(StdIoModuleGuid));
            if (!A.empty())
                return Value::Error("Console.InputLine expects no arguments");
            std::string Line;
            if (!std::getline(*State->Input, Line))
                return State->Input->eof() && !State->Input->bad() ? Value::Error("end of input")
                                                                   : Value::Error("console input failed");
            try
            {
                return Value::String(std::move(Line));
            }
            catch (const std::invalid_argument&)
            {
                return Value::Error("console input is not valid UTF-8");
            }
        });
    auto View = IOType.Class<BinaryView>("ByteBufferView");
    View.Constructor({{"buffer", T::Buffer}},
                     [Key = View.Key](NativeCallFrame& Frame)
                     {
                         const auto& Buffer = Frame.Argument(0);
                         if (!ByteBufferData(Buffer))
                             return Value::Error("expected ByteBuffer");
                         return Key.In(Frame.Machine()).New(BinaryView{Buffer});
                     });
    View.Property("Buffer", T::Buffer, [](BinaryView& V) { return V.Buffer; });
    View.Property("Length", T::Number,
                  [](BinaryView& V) { return Value::Number(static_cast<double>(V.Storage().Data().size())); });
    View.Property(
        "LittleEndian", T::Bool, [](BinaryView& V) { return Value::Bool(V.LittleEndian); },
        [](BinaryView& V, const Value& B)
        {
            V.LittleEndian = B.AsBool();
            return B;
        });
    auto Scalar = [&]<class Field>(std::string Name)
    {
        View.Method(
            "Get" + Name, {T::Number, {{"offset", T::Number}}},
            [Key = View.Key](NativeCallFrame& F)
            { return Value::Number(Key.In(F.Machine()).Get(F.Receiver()).Read<Field>(F.Argument(0).AsNumber())); },
            NativeCallMode::Replayable, &RawViewRead<Field>);
        View.Method(
            "Set" + Name, {T::Void, {{"offset", T::Number}, {"value", T::Number}}},
            [Key = View.Key](NativeCallFrame& F)
            {
                Key.In(F.Machine()).Get(F.Receiver()).Write<Field>(F.Argument(0).AsNumber(), F.Argument(1).AsNumber());
                return Value{};
            },
            NativeCallMode::Replayable, &RawViewWrite<Field>);
    };
    Scalar.operator()<int8_t>("Int8");
    Scalar.operator()<uint8_t>("UInt8");
    Scalar.operator()<int16_t>("Int16");
    Scalar.operator()<uint16_t>("UInt16");
    Scalar.operator()<int32_t>("Int32");
    Scalar.operator()<uint32_t>("UInt32");
    Scalar.operator()<float>("Float32");
    Scalar.operator()<double>("Float64");
    Scalar.operator()<intptr_t>("IntPtr");
#ifdef FEATHER_ENABLE_FFI
    View.Method("Ptr", {T::Pointer, {{"offset", T::Number, Value::Number(0)}}},
                [Key = View.Key](NativeCallFrame& F)
                {
                    return Foreign::BufferPointer(F.Machine(), Key.In(F.Machine()).Get(F.Receiver()).Buffer,
                                                  F.ArgumentOrDefault(0).AsNumber());
                });
    View.StaticMethod("SamePtr", {T::Bool, {{"left", T::Pointer}, {"right", T::Pointer}}}, [](NativeCallFrame& F)
                      { return Value::Bool(Foreign::SamePointer(F.Argument(0), F.Argument(1))); });
    View.Method("GetPointer", {T::Pointer, {{"offset", T::Number}}},
                [Key = View.Key](NativeCallFrame& F)
                {
                    return Foreign::ReadPointer(F.Machine(), Key.In(F.Machine()).Get(F.Receiver()).Buffer,
                                                F.Argument(0).AsNumber());
                });
    View.Method("SetPointer", {T::Void, {{"offset", T::Number}, {"value", T::Pointer}}},
                [Key = View.Key](NativeCallFrame& F)
                {
                    Foreign::WritePointer(Key.In(F.Machine()).Get(F.Receiver()).Buffer, F.Argument(0).AsNumber(),
                                          F.Argument(1));
                    return Value{};
                });
#endif
    auto OpenHandle = [Key = File.Key](NativeCallFrame& Frame)
    {
        const auto& Mode = Frame.Argument(1).AsString();
        auto [Readable, Writable] = ModeAccess(Mode);
        if (!Readable && !Writable)
            return Value::Error("invalid file mode");
        auto Path = FilePath(Frame.Argument(0).AsString());
        std::unique_ptr<std::FILE, decltype(&std::fclose)> Stream(Open(Path, Mode + "b"), std::fclose);
        if (!Stream)
            return Value::Error("cannot open file");
        return Key.In(Frame.Machine()).New(FileHandle{std::move(Stream), Readable, Writable});
    };
    NativeSignature OpenSignature{File.Key.Id, {{"path", T::String}, {"mode", T::String}}};
    File.StaticMethod("Open", OpenSignature, OpenHandle);
    IOType.StaticMethod("OpenFile", OpenSignature, OpenHandle);
    const NativeParameter Path{"path", T::String}, Source{"source", T::String}, Destination{"destination", T::String};

    struct Paths
    {
    };

    auto PathsType = Registry.Class<Paths>("Paths");
    PathsType.StaticMethod(
        "Join", {T::String, {{"first", T::String}, {"second", T::String}}, NativeParameter{"parts", T::String}},
        [](NativeCallFrame& Frame)
        {
            fs::path Result;
            for (const auto& Part : Frame.Arguments())
                Result /= FilePath(Part.AsString());
            return Value::String(PathText(Result.make_preferred()));
        });
    PathsType.StaticMethod("Normalize", {T::String, {Path}}, [](NativeCallFrame& Frame)
                           { return Value::String(PathText(NormalizePath(FilePath(Frame.Argument(0).AsString())))); });
    PathsType.StaticMethod("Parent", {T::String, {Path}}, [](NativeCallFrame& Frame)
                           { return Value::String(PathText(FilePath(Frame.Argument(0).AsString()).parent_path())); });
    PathsType.StaticMethod("FileName", {T::String, {Path}}, [](NativeCallFrame& Frame)
                           { return Value::String(PathText(FilePath(Frame.Argument(0).AsString()).filename())); });
    PathsType.StaticMethod("Stem", {T::String, {Path}}, [](NativeCallFrame& Frame)
                           { return Value::String(PathText(FilePath(Frame.Argument(0).AsString()).stem())); });
    PathsType.StaticMethod("Extension", {T::String, {Path}}, [](NativeCallFrame& Frame)
                           { return Value::String(PathText(FilePath(Frame.Argument(0).AsString()).extension())); });
    PathsType.StaticMethod("IsAbsolute", {T::Bool, {Path}}, [](NativeCallFrame& Frame)
                           { return Value::Bool(FilePath(Frame.Argument(0).AsString()).is_absolute()); });
    PathsType.StaticMethod("Relative", {T::String, {Path, {"base", T::String}}},
                           [](NativeCallFrame& Frame)
                           {
                               auto Relative = RelativePath(FilePath(Frame.Argument(0).AsString()),
                                                            FilePath(Frame.Argument(1).AsString()));
                               if (Relative.empty())
                                   return Value::Error("paths have incompatible roots");
                               return Value::String(PathText(Relative));
                           });
    PathsType.StaticMethod("RealPath", {T::String, {Path}}, [](NativeCallFrame& Frame)
                           { return Value::String(PathText(fs::canonical(FilePath(Frame.Argument(0).AsString())))); });
    for (bool Text : {false, true})
    {
        IOType.StaticMethod(Text ? "ReadAllText" : "ReadAllBytes", {Text ? T::String : T::Buffer, {Path}},
                            [Text](NativeCallFrame& Frame) { return ReadAll(Frame, Text); });
        IOType.StaticMethod(Text ? "WriteAllText" : "WriteAllBytes",
                            {T::Bool, {Path, {Text ? "text" : "buffer", Text ? T::String : T::Buffer}}},
                            [Text](NativeCallFrame& Frame) { return WriteAll(Frame, Text); });
    }
    IOType.StaticMethod(
        "Exists", {T::Bool, {Path}}, [](NativeCallFrame& Frame)
        { return Value::Bool(fs::exists(fs::symlink_status(FilePath(Frame.Argument(0).AsString())))); });
    IOType.StaticMethod("Stat", {Info.Key.Id, {Path}}, [Key = Info.Key](NativeCallFrame& F) { return Stat(F, Key); });
    IOType.StaticMethod("ListDir", {IOType.Type("Array<string>"), {Path}},
                        [](NativeCallFrame& Frame)
                        {
                            auto* Names =
                                Frame.Machine().CreateArray(Frame.Machine().PrimitiveDescriptor(ValueType::String));
                            for (const auto& Entry : fs::directory_iterator(FilePath(Frame.Argument(0).AsString())))
                                Names->AppendArray(Value::String(PathText(Entry.path().filename())));
                            return Value::FromScript(Names);
                        });
    IOType.StaticMethod("TempDir", {T::String, {}},
                        [](NativeCallFrame&) { return Value::String(PathText(fs::temp_directory_path())); });
    IOType.StaticMethod("CreateDirectories", {T::Bool, {Path}},
                        [](NativeCallFrame& Frame)
                        {
                            fs::create_directories(FilePath(Frame.Argument(0).AsString()));
                            return Value::Bool(true);
                        });
    IOType.StaticMethod("CopyFile", {T::Bool, {Source, Destination, {"overwrite", T::Bool, Value::Bool(false)}}},
                        [](NativeCallFrame& Frame)
                        {
                            auto Options = Frame.ArgumentOrDefault(2).AsBool() ? fs::copy_options::overwrite_existing
                                                                               : fs::copy_options::none;
                            return Value::Bool(fs::copy_file(FilePath(Frame.Argument(0).AsString()),
                                                             FilePath(Frame.Argument(1).AsString()), Options));
                        });
    IOType.StaticMethod("Rename", {T::Bool, {Source, Destination}},
                        [](NativeCallFrame& Frame)
                        {
                            fs::rename(FilePath(Frame.Argument(0).AsString()), FilePath(Frame.Argument(1).AsString()));
                            return Value::Bool(true);
                        });
    for (bool Directory : {false, true})
    {
        IOType.StaticMethod(Directory ? "RemoveDirectory" : "RemoveFile", {T::Bool, {Path}},
                            [Directory](NativeCallFrame& Frame)
                            {
                                auto Name = FilePath(Frame.Argument(0).AsString());
#ifdef _WIN32
                                int Result = Directory ? _wrmdir(Name.c_str()) : _wunlink(Name.c_str());
#else
            int Result = Directory ? ::rmdir(Name.c_str()) : ::unlink(Name.c_str());
#endif
                                return Result == 0 ? Value::Bool(true) : Value::Error("path removal failed");
                            });
    }
    IOType.StaticMethod("RemoveAll", {T::Bool, {Path}}, [](NativeCallFrame& Frame)
                        { return Value::Bool(fs::remove_all(FilePath(Frame.Argument(0).AsString())) != 0); });
    File.Method<&FileHandle::IsOpen>("IsOpen");
    File.Method<&FileHandle::IsEof>("IsEof");
    File.Method<&FileHandle::ReadLine>("ReadLine");
    File.Method<&FileHandle::WriteText>("WriteText", {"text"});
    File.Method<&FileHandle::WriteByte>("WriteByte", {"value"});
    File.Method<&FileHandle::Seek>("Seek", {"offset", "origin"});
    File.Method<&FileHandle::Tell>("Tell");
    File.Method<&FileHandle::Close>("Close");
    File.Method<&FileHandle::Flush>("Flush");
    File.Method("Read", {T::Buffer, {{"count", T::Number}}},
                [Key = File.Key](NativeCallFrame& Frame)
                {
                    uint64_t Count;
                    if (!Integer(Frame.Argument(0), Count, 16 * 1024 * 1024))
                        return Value::Error("Read expects a byte count of at most 16 MiB");
                    auto* Stream = Key.In(Frame.Machine()).Get(Frame.Receiver()).Reader();
                    std::string Bytes(static_cast<size_t>(Count), '\0');
                    Bytes.resize(std::fread(Bytes.data(), 1, Bytes.size(), Stream));
                    if (std::ferror(Stream))
                        return Value::Error("file read failed");
                    return ByteBufferLibrary(Frame.Machine()).Create(std::move(Bytes));
                });
    File.Method("WriteBytes", {T::Number, {{"buffer", T::Buffer}}},
                [Key = File.Key](NativeCallFrame& Frame)
                {
                    auto* Bytes = ByteBufferData(Frame.Argument(0));
                    if (!Bytes)
                        return Value::Error("expected ByteBuffer");
                    return Value::Number(Key.In(Frame.Machine()).Get(Frame.Receiver()).Write(*Bytes));
                });
}

StdIoLibrary::StdIoLibrary(Vm& Machine, std::istream& Input, std::ostream& Output)
{
    NativeRegistry Registry(StdIoModuleGuid, "stdio");
    ExportStdIo(Registry);
    ModuleObject = Registry.Install(Machine);
    InitStdIo(Machine, Input, Output);
}

StdIoLibrary::~StdIoLibrary() = default;

Value StdIoLibrary::GetModule() const
{
    return ModuleObject;
}
} // namespace Feather
