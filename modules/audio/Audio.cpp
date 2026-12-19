// audio 原生模块：基于 SDL3 与 opusfile 实现 WAV/Ogg Opus 解码、音频流播放控制及生命周期事件回调。
#include <Feather/NativeModule.h>
#include <SDL3/SDL.h>
#include <opusfile.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <cmath>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <functional>
#include <unordered_map>

namespace
{
using namespace Feather;
constexpr std::size_t MaxAudioBytes = 128 * 1024 * 1024;

class AudioFailure : public std::runtime_error
{
public:
    using std::runtime_error::runtime_error;
};

AudioFailure SdlError(const char* Operation)
{
    return AudioFailure(std::string(Operation) + ": " + SDL_GetError());
}

// 已解码的 PCM 音频片段及其采样格式。
struct Clip
{
    SDL_AudioSpec Spec{};
    std::vector<std::uint8_t> Samples;

    std::size_t FrameBytes() const
    {
        return SDL_AUDIO_FRAMESIZE(Spec);
    }

    std::size_t Frames() const
    {
        return Samples.size() / FrameBytes();
    }

    double Duration() const
    {
        return static_cast<double>(Frames()) / Spec.freq;
    }
};

// 读取并解码音频文件（按魔数 "OggS" 区分 Ogg Opus 与 WAV，限制最大 128 MiB）。
Clip LoadClip(const std::string& Path)
{
    if (Path.find('\0') != std::string::npos)
        throw AudioFailure("invalid audio path");
    const std::filesystem::path FilePath(std::u8string(Path.begin(), Path.end()));
    std::ifstream File(FilePath, std::ios::binary | std::ios::ate);
    const auto Size = static_cast<std::streamoff>(File.tellg());
    if (Size <= 0 || Size > static_cast<std::streamoff>(MaxAudioBytes))
        throw AudioFailure("audio file is unreadable, empty or exceeds 128 MiB");
    std::vector<unsigned char> Bytes(static_cast<std::size_t>(Size));
    File.seekg(0);
    if (!File.read(reinterpret_cast<char*>(Bytes.data()), Size))
        throw AudioFailure("could not read audio file");

    Clip Result;
    if (Bytes.size() >= 4 && std::memcmp(Bytes.data(), "OggS", 4) == 0)
    {
        int Code = 0;
        std::unique_ptr<OggOpusFile, decltype(&op_free)> Opus(op_open_memory(Bytes.data(), Bytes.size(), &Code),
                                                              op_free);
        if (!Opus)
            throw AudioFailure("could not open Ogg Opus (" + std::to_string(Code) + ")");
        Result.Spec = {SDL_AUDIO_S16, 2, 48000};
        std::array<opus_int16, 5760 * 2> Buffer;
        for (;;)
        {
            int Frames = op_read_stereo(Opus.get(), Buffer.data(), static_cast<int>(Buffer.size()));
            if (Frames == 0)
                break;
            if (Frames < 0)
                throw AudioFailure("could not decode Ogg Opus (" + std::to_string(Frames) + ")");
            const auto Count = static_cast<std::size_t>(Frames) * Result.FrameBytes();
            if (Count > MaxAudioBytes - Result.Samples.size())
                throw AudioFailure("decoded audio exceeds 128 MiB");
            const auto* Data = reinterpret_cast<const std::uint8_t*>(Buffer.data());
            Result.Samples.insert(Result.Samples.end(), Data, Data + Count);
        }
    }
    else
    {
        auto* Input = SDL_IOFromConstMem(Bytes.data(), Bytes.size());
        if (!Input)
            throw SdlError("could not read WAV");
        Uint8* Data = nullptr;
        Uint32 Length = 0;
        if (!SDL_LoadWAV_IO(Input, true, &Result.Spec, &Data, &Length))
            throw SdlError("could not decode WAV");
        std::unique_ptr<Uint8, decltype(&SDL_free)> Samples(Data, SDL_free);
        if (Length > MaxAudioBytes)
            throw AudioFailure("decoded audio exceeds 128 MiB");
        if (Length)
            Result.Samples.assign(Data, Data + Length);
    }
    if (Result.Spec.freq <= 0 || Result.FrameBytes() == 0 || Result.Samples.empty() ||
        Result.Samples.size() % Result.FrameBytes() != 0)
        throw AudioFailure("invalid or empty decoded audio");
    return Result;
}

// 封装 SDL3 默认播放设备与音频流，负责数据入队及循环播放时的后台续填。
class Device
{
public:
    explicit Device(const Clip& Input) : Source(Input)
    {
        const auto& Spec = Source.Spec;
        if (!SDL_InitSubSystem(SDL_INIT_AUDIO))
            throw SdlError("could not initialize audio");
        Stream = SDL_OpenAudioDeviceStream(SDL_AUDIO_DEVICE_DEFAULT_PLAYBACK, &Spec, nullptr, nullptr);
        if (!Stream)
        {
            auto Failure = SdlError("could not open audio device");
            SDL_QuitSubSystem(SDL_INIT_AUDIO);
            throw Failure;
        }
    }

    ~Device()
    {
        SDL_DestroyAudioStream(Stream);
        SDL_QuitSubSystem(SDL_INIT_AUDIO);
    }

    Device(const Device&) = delete;
    Device& operator=(const Device&) = delete;

    // 首次投递（支持从指定帧偏移开始）。各轮循环间不清空流，以保证重采样器看到连续帧序列。
    void Queue(std::size_t Frame, bool Repeat)
    {
        PutTail(Frame * Source.FrameBytes());
        SetLoop(Repeat);
    }

    void SetLoop(bool Repeat)
    {
        // SDL 会与正在执行的回调同步注册状态；解绑后 VM 线程即可安全补齐当前轮次剩余采样并 flush。
        if (!SDL_SetAudioStreamGetCallback(Stream, Repeat ? Refill : nullptr, Repeat ? this : nullptr))
            throw SdlError("could not configure audio loop");
        if (!Repeat)
        {
            if (Cursor != 0)
                PutTail(Cursor);
            Cursor = 0;
            if (!SDL_FlushAudioStream(Stream))
                throw SdlError("could not flush audio");
        }
    }

    SDL_AudioStream* Stream = nullptr;
    std::atomic<bool> Failed{false};

private:
    const Clip& Source;
    std::size_t Cursor = 0;

    void PutTail(std::size_t Start)
    {
        const auto Count = static_cast<int>(Source.Samples.size() - Start);
        if (Count && !SDL_PutAudioStreamData(Stream, Source.Samples.data() + Start, Count))
            throw SdlError("could not queue audio");
    }

    // 在 SDL 音频线程的流锁保护下执行，严禁在此访问 VM 状态。
    static void SDLCALL Refill(void* Context, SDL_AudioStream* Stream, int Additional, int) noexcept
    {
        auto& D = *static_cast<Device*>(Context);
        if (Additional <= 0 || D.Failed.load())
            return;
        const auto& Bytes = D.Source.Samples;
        const auto Frame = D.Source.FrameBytes();
        auto Need = (static_cast<std::size_t>(Additional) + Frame - 1) / Frame * Frame;
        while (Need > 0)
        {
            const auto Count = std::min(Need, Bytes.size() - D.Cursor);
            if (!SDL_PutAudioStreamData(Stream, Bytes.data() + D.Cursor, static_cast<int>(Count)))
            {
                D.Failed.store(true);
                return;
            }
            D.Cursor += Count;
            if (D.Cursor == Bytes.size())
                D.Cursor = 0;
            Need -= Count;
        }
    }
};

enum class Event
{
    Play,
    Paused,
    Stopped,
    Finished
};
constexpr std::array EventNames{"OnPlay", "OnPaused", "OnStoped", "OnFinished"};

std::optional<Event> FindEvent(const Value& Key)
{
    if (Key.GetType() != ValueType::String)
        return std::nullopt;
    const auto& Name = Key.AsString();
    if (Name == "onPlay")
        return Event::Play;
    if (Name == "OnStopped")
        return Event::Stopped;
    for (std::size_t Index = 0; Index < EventNames.size(); ++Index)
        if (Name == EventNames[Index])
            return static_cast<Event>(Index);
    return std::nullopt;
}

// 暴露给脚本的音频对象，管理播放状态、设备句柄、VM 空闲轮询钩子以及 GC 可见的事件委托。
class Sound final
{
public:
    Sound(Vm& Owner, Clip Input) : Owner(Owner), Samples(std::move(Input))
    {
    }

    std::weak_ptr<NativeObject> Self;

    Value GetMember(const Value& Key)
    {
        if (auto Which = FindEvent(Key))
            return Callbacks[static_cast<std::size_t>(*Which)];
        if (Key.GetType() == ValueType::String && Key.AsString() == "Duration" && !Closed)
            return Value::Number(Samples.Duration());
        return Value::Error("unknown or unavailable audio member");
    }

    Value SetMember(const Value& Key, const Value& Input)
    {
        auto Which = FindEvent(Key);
        if (!Which || Closed)
            return Value::Error("audio member is not writable");
        if (Input.GetType() != ValueType::Null && !Machine().IsCallable(Input))
            return Value::Error("audio delegate must be callable or null");
        const auto Index = static_cast<std::size_t>(*Which);
        if (Input.GetType() == ValueType::Null)
            Self.lock()->RemoveGcVisibleMember(EventNames[Index]);
        else
            Self.lock()->SetGcVisibleMember(EventNames[Index], Input);
        Callbacks[Index] = Input;
        return Input;
    }

    Value Loop() const
    {
        if (Closed)
            return Value::Error("closed audio sound");
        return Value::Bool(Looping);
    }

    Value SetLoop(const Value& Input)
    {
        if (Closed)
            return Value::Error("closed audio sound");
        if (Input.GetType() != ValueType::Bool)
            return Value::Error("Loop expects a bool");
        const bool Next = Input.AsBool();
        if (Next != Looping && Output && !Drained)
            Output->SetLoop(Next);
        Looping = Next;
        return Input;
    }

    Value Play()
    {
        if (Playing)
            return Value::Bool(true);
        auto Hook = Machine().RegisterIdleHook(
            [this, Weak = Self](double)
            {
                auto Handle = Weak.lock();
                return Handle ? Poll() : Value::Bool(false);
            });
        if (!Output)
        {
            auto New = std::make_unique<Device>(Samples);
            New->Queue(Offset, Looping);
            Output = std::move(New);
        }
        else if (Drained)
        {
            Output->Queue(Offset, Looping);
        }
        if (!SDL_ResumeAudioStreamDevice(Output->Stream))
            throw SdlError("could not resume audio");
        Playing = true;
        Drained = false;
        Idle = std::move(Hook);
        return Notify(Event::Play);
    }

    Value Pause()
    {
        if (!Playing)
            return Value::Bool(true);
        if (!SDL_PauseAudioStreamDevice(Output->Stream))
            throw SdlError("could not pause audio");
        Playing = false;
        Idle.reset();
        return Notify(Event::Paused);
    }

    Value Seek(double Seconds)
    {
        if (!std::isfinite(Seconds) || Seconds < 0 || Seconds > Samples.Duration())
            return Value::Error("audio seek position is outside the sound");
        const auto Frame =
            Seconds == Samples.Duration() ? Samples.Frames() : static_cast<std::size_t>(Seconds * Samples.Spec.freq);
        if (Output)
        {
            auto New = std::make_unique<Device>(Samples);
            New->Queue(Frame, Looping);
            if (Playing)
            {
                if (!SDL_PauseAudioStreamDevice(Output->Stream))
                    throw SdlError("could not pause audio for seek");
                if (!SDL_ResumeAudioStreamDevice(New->Stream))
                {
                    auto Failure = SdlError("could not resume audio after seek");
                    if (!SDL_ResumeAudioStreamDevice(Output->Stream))
                        Reset(Offset);
                    throw Failure;
                }
            }
            Output = std::move(New);
            Drained = false;
        }
        Offset = Frame;
        return Value::Bool(true);
    }

    Value Stop()
    {
        const bool Changed = (Output && !Drained) || Offset != 0;
        Reset(0);
        return Changed ? Notify(Event::Stopped) : Value::Bool(true);
    }

    Value Close()
    {
        Reset(0);
        for (std::size_t Index = 0; Index < EventNames.size(); ++Index)
        {
            Self.lock()->RemoveGcVisibleMember(EventNames[Index]);
            Callbacks[Index] = {};
        }
        std::vector<std::uint8_t>().swap(Samples.Samples);
        Closed = true;
        return Value::Bool(true);
    }

    bool IsClosed() const
    {
        return Closed;
    }

private:
    Vm& Owner;

    Vm& Machine()
    {
        return Owner;
    }

    void Reset(std::size_t Frame)
    {
        Idle.reset();
        Output.reset();
        Playing = false;
        Drained = false;
        Offset = Frame;
    }

    Value Notify(Event Which)
    {
        const auto Callback = Callbacks[static_cast<std::size_t>(Which)];
        if (Callback.GetType() != ValueType::Null)
        {
            auto Result = Machine().Call(Callback, {Value::FromObject(Self.lock())});
            if (Result.IsError())
                return Result;
        }
        return Value::Bool(true);
    }

    Value Poll()
    {
        if (!Playing)
            return Value::Bool(false);
        if (Output->Failed.load())
        {
            Reset(0);
            return Value::Error("audio loop refill failed");
        }
        if (Looping)
            return Value::Bool(false);
        const int Queued = SDL_GetAudioStreamQueued(Output->Stream);
        const int Available = SDL_GetAudioStreamAvailable(Output->Stream);
        if (Queued < 0 || Available < 0)
        {
            auto Failure = Value::Error(std::string("could not query audio: ") + SDL_GetError());
            Reset(0);
            return Failure;
        }
        if (Queued || Available)
            return Value::Bool(false);
        // 保持设备打开，确保最后提交的硬件缓冲区能够完整播放完毕。
        Idle.reset();
        Playing = false;
        Drained = true;
        Offset = 0;
        return Notify(Event::Finished);
    }

    Clip Samples;
    std::array<Value, EventNames.size()> Callbacks;
    std::unique_ptr<Device> Output;
    std::shared_ptr<IdleRegistration> Idle;
    std::size_t Offset = 0;
    bool Playing = false;
    bool Looping = false;
    bool Drained = false;
    bool Closed = false;
};

constexpr NativeModuleGuid AudioGuid{
    {0x47, 0xf1, 0x5c, 0xe1, 0xa3, 0x72, 0x45, 0x4b, 0xa1, 0xe7, 0xd8, 0x68, 0xd4, 0xfb, 0x93, 0x24}};
} // namespace

// 导出 audio 模块的 Sound 类型、Open 工厂函数及播放控制/事件属性绑定。
extern "C" FEATHER_NATIVE_EXPORT void FeatherExportTypes(Feather::NativeRegistry& Module)
{
    using Type = Feather::NativeValueType;
    auto Sounds = Module.Class<Sound>("Sound");
    auto Key = Sounds.Key;
    Sounds.Property("Duration", Type::Number, [](Sound& S) { return S.GetMember(Value::String("Duration")); });
    Sounds.Property(
        "Loop", Type::Bool, [](Sound& S) { return S.Loop(); }, [](Sound& S, const Value& V) { return S.SetLoop(V); });
    auto EventProperty = [&](const char* Name)
    {
        auto Key = Value::String(Name);
        Sounds.Property(
            Name, Type::Dynamic, [Key](Sound& S) { return S.GetMember(Key); },
            [Key](Sound& S, const Value& V) { return S.SetMember(Key, V); });
    };
    for (auto Name : EventNames)
        EventProperty(Name);
    EventProperty("onPlay");
    EventProperty("OnStopped");
    Module.Function("Open", {Key.Id, {{"path", Type::String}}},
                    [Key](NativeCallFrame& Frame)
                    {
                        auto& Class = Key.In(Frame.Machine());
                        auto V = Class.New(Frame.Machine(), LoadClip(Frame.Argument(0).AsString()));
                        Class.Get(V).Self = V.AsNativeObject();
                        return V;
                    });
    auto Command = [&](std::string Name, Value (Sound::*Action)())
    {
        Sounds.Method(Name, {Type::Bool, {}},
                      [Action, Key](NativeCallFrame& Frame)
                      {
                          auto& Handle = Key.In(Frame.Machine()).Get(Frame.Receiver());
                          if (Handle.IsClosed())
                              return Value::Error("closed audio sound");
                          return (Handle.*Action)();
                      });
    };
    Command("Play", &Sound::Play);
    Command("Pause", &Sound::Pause);
    Command("Stop", &Sound::Stop);
    Command("Close", &Sound::Close);
    Sounds.Method("Seek", {Type::Bool, {{"seconds", Type::Number}}},
                  [Key](NativeCallFrame& Frame)
                  {
                      auto& Handle = Key.In(Frame.Machine()).Get(Frame.Receiver());
                      if (Handle.IsClosed())
                          return Value::Error("closed audio sound");
                      return Handle.Seek(Frame.Argument(0).AsNumber());
                  });
}

extern "C" FEATHER_NATIVE_EXPORT const Feather::NativeModuleDescriptor* FeatherNativeModule()
{
    static const Feather::NativeModuleDescriptor Descriptor{AudioGuid, "audio", nullptr};
    return &Descriptor;
}
