// Creator 5 video: decoding a frame takes longer than a game frame on this CPU, so
// it happens on its own thread, up to SLOTS frames ahead, each converted to the
// game's 400x240 as it's decoded. ProcessVideo keeps the engine's timing (the next
// frame goes up once the shown one's time has passed) and only takes a ready frame.
// Included at the end of Video.cpp in place of its ProcessVideo.
#include <pthread.h>

namespace C5
{
// from C5RenderDevice.cpp
void VideoToImage(uint32 *dst, int32 width, int32 height, uint8 *y, uint8 *u, uint8 *v, int32 strideY, int32 strideU, int32 strideV,
                  int32 shiftX, int32 shiftY);
void ShowVideoImage(const uint32 *picture);
} // namespace C5

namespace C5Video
{
const int32 SLOTS      = 3;
const int32 FIRST_WAIT = 300; // x 10 ms: how long the first frame may take

struct Slot {
    double time;    // when this frame's own time ends, as th_granule_time gives it
    bool32 repeat;  // Theora repeated the last picture: only the time moves on
    uint32 picture[400 * 240];
};
Slot slots[SLOTS];
int32 readPos, writePos, count;
bool32 ended, running;
volatile bool32 stopping;
double shownTime;
pthread_t thread;
pthread_mutex_t lock  = PTHREAD_MUTEX_INITIALIZER;
pthread_cond_t change = PTHREAD_COND_INITIALIZER;

// the next Theora packet, reading more of the file as needed; false at its end
bool NextPacket()
{
    while (ogg_stream_packetout(&VideoManager::to, &VideoManager::op) <= 0) {
        char *buffer = ogg_sync_buffer(&VideoManager::oy, 0x1000);
        int32 got    = (int32)ReadBytes(&VideoManager::file, buffer, 0x1000);
        if (got <= 0)
            return false;
        ogg_sync_wrote(&VideoManager::oy, got);
        while (ogg_sync_pageout(&VideoManager::oy, &VideoManager::og) > 0) ogg_stream_pagein(&VideoManager::to, &VideoManager::og);
    }
    return true;
}

// the picture, cropped to the frame's visible area as the engine does
void Convert(uint32 *dst, th_ycbcr_buffer yuv)
{
    th_info &ti = VideoManager::ti;
    int32 dataPos = (ti.pic_x & 0xFFFFFFFE) + (ti.pic_y & 0xFFFFFFFE) * yuv[0].stride;
    switch (VideoManager::pixelFormat) {
        default: break;
        case TH_PF_444:
            C5::VideoToImage(dst, yuv[0].width, yuv[0].height, &yuv[0].data[dataPos], &yuv[1].data[dataPos], &yuv[2].data[dataPos],
                             yuv[0].stride, yuv[1].stride, yuv[2].stride, 0, 0);
            break;
        case TH_PF_422: {
            int32 chroma = yuv[1].stride * ti.pic_y + (ti.pic_x >> 1);
            C5::VideoToImage(dst, yuv[0].width, yuv[0].height, &yuv[0].data[dataPos], &yuv[1].data[chroma], &yuv[2].data[chroma],
                             yuv[0].stride, yuv[1].stride, yuv[2].stride, 1, 0);
            break;
        }
        case TH_PF_420: {
            int32 chroma = yuv[1].stride * (ti.pic_y >> 1) + (ti.pic_x >> 1);
            C5::VideoToImage(dst, yuv[0].width, yuv[0].height, &yuv[0].data[dataPos], &yuv[1].data[chroma], &yuv[2].data[chroma],
                             yuv[0].stride, yuv[1].stride, yuv[2].stride, 1, 1);
            break;
        }
    }
}

void *Decode(void *unused)
{
    (void)unused;
    while (!stopping) {
        pthread_mutex_lock(&lock);
        while (count == SLOTS && !stopping) pthread_cond_wait(&change, &lock);
        pthread_mutex_unlock(&lock);
        if (stopping)
            break;

        if (!NextPacket()) {
            pthread_mutex_lock(&lock);
            ended = true;
            pthread_cond_broadcast(&change);
            pthread_mutex_unlock(&lock);
            break;
        }
        ogg_int64_t granule = 0;
        int32 result        = th_decode_packetin(VideoManager::td, &VideoManager::op, &granule);
        if (result != 0 && result != TH_DUPFRAME)
            continue; // not a picture: a header or a bad packet
        Slot *slot   = &slots[writePos];
        slot->repeat = result == TH_DUPFRAME;
        if (!slot->repeat) {
            th_ycbcr_buffer yuv;
            th_decode_ycbcr_out(VideoManager::td, yuv);
            Convert(slot->picture, yuv);
        }
        slot->time = th_granule_time(VideoManager::td, granule);

        pthread_mutex_lock(&lock);
        writePos = (writePos + 1) % SLOTS;
        count++;
        pthread_cond_broadcast(&change);
        pthread_mutex_unlock(&lock);
    }
    return NULL;
}

void Start()
{
    readPos = writePos = count = 0;
    ended = stopping = false;
    shownTime        = 0;
    running          = pthread_create(&thread, NULL, Decode, NULL) == 0;
    if (!running)
        ended = true;
}

void Stop()
{
    if (!running)
        return;
    pthread_mutex_lock(&lock);
    stopping = true;
    pthread_cond_broadcast(&change);
    pthread_mutex_unlock(&lock);
    pthread_join(thread, NULL);
    running = false;
}

// shows the next decoded frame; false if there's none yet
bool ShowNext()
{
    if (!count)
        return false;
    Slot *slot = &slots[readPos];
    if (!slot->repeat)
        C5::ShowVideoImage(slot->picture);
    shownTime = slot->time;
    readPos   = (readPos + 1) % SLOTS;
    count--;
    pthread_cond_broadcast(&change);
    return true;
}
} // namespace C5Video

void RSDK::ProcessVideo()
{
    bool32 finished = false;

    if (VideoManager::initializing) {
        // the first frame goes up at once, as the engine's own player does
        C5Video::Start();
        pthread_mutex_lock(&C5Video::lock);
        for (int32 i = 0; i < C5Video::FIRST_WAIT && !C5Video::count && !C5Video::ended; ++i) {
            struct timespec until;
            clock_gettime(CLOCK_REALTIME, &until);
            until.tv_nsec += 10000000;
            if (until.tv_nsec >= 1000000000) {
                until.tv_sec++;
                until.tv_nsec -= 1000000000;
            }
            pthread_cond_timedwait(&C5Video::change, &C5Video::lock, &until);
        }
        if (!C5Video::ShowNext())
            finished = true;
        pthread_mutex_unlock(&C5Video::lock);
        VideoManager::initializing = false;
    }
    else {
        double streamPos = GetVideoStreamPos();
        if (streamPos <= -1.0)
            engine.displayTime += (1.0 / 60.0); // deltaTime frame-step
        else
            engine.displayTime = streamPos;

#if RETRO_USE_MOD_LOADER
        RunModCallbacks(MODCB_ONVIDEOSKIPCB, (void *)engine.skipCallback);
#endif
        if (engine.skipCallback && engine.skipCallback())
            finished = true;

        if (!finished) {
            pthread_mutex_lock(&C5Video::lock);
            if (engine.displayTime >= engine.videoStartDelay + C5Video::shownTime) {
                // a frame that isn't ready yet keeps the last one up a little longer
                if (!C5Video::ShowNext() && C5Video::ended)
                    finished = true;
            }
            pthread_mutex_unlock(&C5Video::lock);
        }
    }

    if (finished) {
        C5Video::Stop();
        CloseFile(&VideoManager::file);

        // Flush everything out
        while (ogg_sync_pageout(&VideoManager::oy, &VideoManager::og) > 0) ogg_stream_pagein(&VideoManager::to, &VideoManager::og);

        ogg_stream_clear(&VideoManager::to);
        th_decode_free(VideoManager::td);
        th_comment_clear(&VideoManager::tc);
        th_info_clear(&VideoManager::ti);
        ogg_sync_clear(&VideoManager::oy);

        videoSettings.shaderID    = engine.storedShaderID;
        videoSettings.screenCount = 1;
        if (ENGINE_VERSION == 5)
            sceneInfo.state = engine.storedState;
#if RETRO_REV0U
        else if (ENGINE_VERSION == 3)
            RSDK::Legacy::gameMode = engine.storedState;
#endif
    }
}
