// Creator 5 audio device: the printer has no speaker for this, so the game's sound
// is sent to a browser instead. It serves a page on C5_AUDIO_PORT (8095) that plays
// what it streams; nothing is mixed while no page is listening. See README.md.
#define LockAudioDevice()
#define UnlockAudioDevice()

#include <thread>

namespace RSDK
{
class AudioDevice : public AudioDeviceBase
{
public:
    static bool32 Init();
    static void Release();

    static void FrameInit() {}

    inline static void HandleStreamLoad(ChannelInfo *channel, bool32 async)
    {
        if (async) {
            std::thread thread(LoadStream, channel);
            thread.detach();
        }
        else
            LoadStream(channel);
    }

private:
    static uint8 contextInitialized;

    static void InitAudioChannels();
};
} // namespace RSDK
