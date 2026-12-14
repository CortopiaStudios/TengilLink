// HEVC decoding: AMediaCodec (async) renders into an AImageReader; the main thread wraps the newest
// AHardwareBuffer in an EGLImage and samples it as GL_TEXTURE_EXTERNAL_OES. No copies on the CPU.

#include "client.h"

#include <pthread.h>
#include <string.h>
#include <time.h>

#include <android/hardware_buffer.h>
#include <media/NdkImageReader.h>
#include <media/NdkMediaCodec.h>
#include <EGL/eglext.h>
#include <GLES2/gl2ext.h>

#define MAX_IMAGES 24      // reader queue depth: the Qualcomm HEVC decoder dequeues up to 17 output buffers
#define HELD 3             // images the main thread keeps, so the GPU is done with one before it goes back
#define RING 64            // frame infos by sequence number
#define CACHE 12           // EGLImages by AHardwareBuffer
#define INPUTS 32

const char *volatile g_dec_phase = "idle";
static const char *volatile g_out_phase = "idle";
static volatile uint32_t g_n_inputs_cb, g_n_outputs_cb;
static pthread_mutex_t g_lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t g_input_cond = PTHREAD_COND_INITIALIZER;
static pthread_cond_t g_output_cond = PTHREAD_COND_INITIALIZER;
static pthread_mutex_t g_codec_lock = PTHREAD_MUTEX_INITIALIZER;  // held while the output thread calls into the codec

static struct {
    AMediaCodec *codec;
    AImageReader *reader;
    uint32_t width, height;
    uint32_t generation;              // bumped when the reader is replaced
    int32_t inputs[INPUTS];           // free input buffer indices from the codec
    uint32_t in_head, in_tail;
    int32_t outputs[INPUTS];          // decoded buffers waiting to go to the reader
    uint32_t out_head, out_tail;
    bool output_thread;
    bool need_idr;
    int64_t last_idr_request;
    uint64_t seq;                     // last submitted
    tl_frame_info info[RING];
    int64_t received[RING];
    int64_t decoded[RING];
    uint32_t dropped;
    uint32_t n_received, n_queued, n_decoded, n_acquired, n_skipped_idr, n_bad_ts;
    int64_t last_log;
} D;

// Main-thread state: images held and EGLImages made from their buffers.
static struct {
    uint32_t generation;
    AImage *held[HELD];
    struct { AHardwareBuffer *hb; EGLImageKHR image; GLuint tex; } cache[CACHE];
    uint32_t cache_next;
    PFNEGLGETNATIVECLIENTBUFFERANDROIDPROC get_client_buffer;
    PFNEGLCREATEIMAGEKHRPROC create_image;
    PFNEGLDESTROYIMAGEKHRPROC destroy_image;
    PFNGLEGLIMAGETARGETTEXTURE2DOESPROC image_target;
} M;

// --- codec callbacks (codec thread) -----------------------------------------------

static void on_input(AMediaCodec *codec, void *user, int32_t index)
{
    (void)user;
    g_n_inputs_cb++;
    pthread_mutex_lock(&g_lock);
    if (codec == D.codec && D.in_head - D.in_tail < INPUTS) {
        D.inputs[D.in_head++ % INPUTS] = index;
        pthread_cond_signal(&g_input_cond);
    }
    pthread_mutex_unlock(&g_lock);
}

// Codec callbacks run on the codec's looper, so they must not call back into the codec: a synchronous
// call such as releaseOutputBuffer waits on that same looper and never returns. They only queue work.
static void on_output(AMediaCodec *codec, void *user, int32_t index, AMediaCodecBufferInfo *bi)
{
    (void)user;
    g_n_outputs_cb++;
    uint64_t seq = (uint64_t)bi->presentationTimeUs;
    pthread_mutex_lock(&g_lock);
    if (codec == D.codec && D.out_head - D.out_tail < INPUTS) {
        D.decoded[seq % RING] = client_now();
        D.n_decoded++;
        D.outputs[D.out_head++ % INPUTS] = index;
        pthread_cond_signal(&g_output_cond);
    }
    pthread_mutex_unlock(&g_lock);
}

// Sends decoded buffers on to the image reader, where the main thread picks them up.
static void *output_thread(void *arg)
{
    (void)arg;
    for (;;) {
        pthread_mutex_lock(&g_lock);
        while (D.out_head == D.out_tail) pthread_cond_wait(&g_output_cond, &g_lock);
        int32_t index = D.outputs[D.out_tail++ % INPUTS];
        pthread_mutex_unlock(&g_lock);
        g_out_phase = "release";
        pthread_mutex_lock(&g_codec_lock);
        if (D.codec) AMediaCodec_releaseOutputBuffer(D.codec, (size_t)index, true);
        pthread_mutex_unlock(&g_codec_lock);
        g_out_phase = "idle";
    }
    return NULL;
}

static void on_format(AMediaCodec *codec, void *user, AMediaFormat *format)
{
    (void)codec;
    (void)user;
    LOG("decoder output format: %s", AMediaFormat_toString(format));
}

static void on_error(AMediaCodec *codec, void *user, media_status_t err, int32_t action, const char *detail)
{
    (void)codec;
    (void)user;
    LOG("decoder error %d (action %d): %s", err, action, detail ? detail : "");
    pthread_mutex_lock(&g_lock);
    D.need_idr = true;
    pthread_mutex_unlock(&g_lock);
}

// --- network thread -------------------------------------------------------------

static void codec_destroy(void)
{
    pthread_mutex_lock(&g_codec_lock);
    pthread_mutex_lock(&g_lock);
    AMediaCodec *c = D.codec;
    D.codec = NULL;  // callbacks from c are ignored from here on
    D.in_head = D.in_tail = 0;
    D.out_head = D.out_tail = 0;
    pthread_mutex_unlock(&g_lock);
    pthread_mutex_unlock(&g_codec_lock);
    if (c) {
        AMediaCodec_stop(c);
        AMediaCodec_delete(c);
    }
}

void dec_configure(uint32_t width, uint32_t height)
{
    if (!D.output_thread) {
        pthread_t t;
        pthread_create(&t, NULL, output_thread, NULL);
        pthread_detach(t);
        D.output_thread = true;
    }
    codec_destroy();
    if (width != D.width || height != D.height || !D.reader) {
        pthread_mutex_lock(&g_lock);  // the main thread uses the reader under this lock
        if (D.reader) AImageReader_delete(D.reader);
        D.reader = NULL;
        media_status_t r = AImageReader_newWithUsage((int32_t)width, (int32_t)height, AIMAGE_FORMAT_PRIVATE,
                                                     AHARDWAREBUFFER_USAGE_GPU_SAMPLED_IMAGE, MAX_IMAGES, &D.reader);
        D.generation++;
        D.width = width;
        D.height = height;
        pthread_mutex_unlock(&g_lock);
        if (r != AMEDIA_OK) { LOG("AImageReader_newWithUsage failed: %d", r); D.reader = NULL; return; }
    }
    ANativeWindow *window = NULL;
    AImageReader_getWindow(D.reader, &window);

    AMediaCodec *c = AMediaCodec_createDecoderByType("video/hevc");
    if (!c) { LOG("no HEVC decoder"); return; }
    AMediaFormat *f = AMediaFormat_new();
    AMediaFormat_setString(f, AMEDIAFORMAT_KEY_MIME, "video/hevc");
    AMediaFormat_setInt32(f, AMEDIAFORMAT_KEY_WIDTH, (int32_t)width);
    AMediaFormat_setInt32(f, AMEDIAFORMAT_KEY_HEIGHT, (int32_t)height);
    AMediaFormat_setInt32(f, "low-latency", 1);
    AMediaFormat_setInt32(f, "vendor.qti-ext-dec-low-latency.enable", 1);
    AMediaFormat_setInt32(f, "priority", 0);  // realtime
    AMediaCodecOnAsyncNotifyCallback cb = { on_input, on_output, on_format, on_error };
    media_status_t r = AMediaCodec_setAsyncNotifyCallback(c, cb, NULL);
    if (r == AMEDIA_OK) r = AMediaCodec_configure(c, f, window, NULL, 0);
    AMediaFormat_delete(f);
    pthread_mutex_lock(&g_lock);
    D.codec = c;
    D.need_idr = true;
    pthread_mutex_unlock(&g_lock);
    if (r == AMEDIA_OK) r = AMediaCodec_start(c);
    if (r != AMEDIA_OK) { LOG("decoder setup failed: %d", r); codec_destroy(); return; }
    LOG("decoder ready: %ux%u", width, height);
}

void dec_reset(void)
{
    codec_destroy();  // the reader stays, so the last picture can keep showing
}

static void request_idr(void)
{
    int64_t now = client_now();
    if (now - D.last_idr_request < 200000000ll) return;
    D.last_idr_request = now;
    net_send(TL_MSG_IDR_REQUEST, NULL, 0);
}

void dec_submit(const tl_frame_info *info, const uint8_t *data, uint32_t size, int64_t received)
{
    if (!D.codec) return;
    bool idr = (info->flags & TL_FRAME_IDR) != 0;
    pthread_mutex_lock(&g_lock);
    D.n_received++;
    if (D.need_idr && !idr) {
        D.n_skipped_idr++;
        pthread_mutex_unlock(&g_lock);
        request_idr();
        return;
    }
    // Wait briefly for an input buffer. If the decoder is backed up (nobody is showing frames), drop and resync later.
    struct timespec until;
    clock_gettime(CLOCK_REALTIME, &until);
    until.tv_nsec += 30000000;
    if (until.tv_nsec >= 1000000000) { until.tv_sec++; until.tv_nsec -= 1000000000; }
    g_dec_phase = "wait input";
    while (D.codec && D.in_head == D.in_tail)
        if (pthread_cond_timedwait(&g_input_cond, &g_lock, &until) != 0) break;
    if (!D.codec || D.in_head == D.in_tail) {
        D.need_idr = true;
        D.dropped++;
        g_dec_phase = "idle";
        pthread_mutex_unlock(&g_lock);
        return;
    }
    int32_t index = D.inputs[D.in_tail++ % INPUTS];
    uint64_t seq = ++D.seq;
    D.info[seq % RING] = *info;
    D.received[seq % RING] = received;
    D.decoded[seq % RING] = 0;
    if (idr) D.need_idr = false;
    AMediaCodec *c = D.codec;
    pthread_mutex_unlock(&g_lock);

    size_t cap = 0;
    g_dec_phase = "get input";
    uint8_t *buf = AMediaCodec_getInputBuffer(c, (size_t)index, &cap);
    if (!buf || cap < size) {
        LOG("input buffer too small (%zu < %u)", cap, size);
        AMediaCodec_queueInputBuffer(c, (size_t)index, 0, 0, (uint64_t)seq, 0);
        pthread_mutex_lock(&g_lock);
        D.need_idr = true;
        pthread_mutex_unlock(&g_lock);
        return;
    }
    memcpy(buf, data, size);
    g_dec_phase = "queue";
    media_status_t qr = AMediaCodec_queueInputBuffer(c, (size_t)index, 0, size, (uint64_t)seq, 0);
    if (qr != AMEDIA_OK) LOG("queueInputBuffer: %d", qr);
    else D.n_queued++;
    g_dec_phase = "idle";
}

// --- main thread ------------------------------------------------------------------

static void cache_clear(void)
{
    for (uint32_t i = 0; i < CACHE; i++) {
        if (M.cache[i].image) M.destroy_image(eglGetCurrentDisplay(), M.cache[i].image);
        if (M.cache[i].tex) glDeleteTextures(1, &M.cache[i].tex);
        memset(&M.cache[i], 0, sizeof(M.cache[i]));
    }
}

void dec_new_context(void)
{
    // The textures went with the old context. The EGLImages belong to the display, which stays.
    for (uint32_t i = 0; i < CACHE; i++) {
        if (M.cache[i].image && M.destroy_image) M.destroy_image(eglGetCurrentDisplay(), M.cache[i].image);
        memset(&M.cache[i], 0, sizeof(M.cache[i]));
    }
}

static GLuint texture_for(AHardwareBuffer *hb)
{
    for (uint32_t i = 0; i < CACHE; i++) if (M.cache[i].hb == hb) return M.cache[i].tex;
    uint32_t i = M.cache_next++ % CACHE;
    if (M.cache[i].image) M.destroy_image(eglGetCurrentDisplay(), M.cache[i].image);
    if (!M.cache[i].tex) glGenTextures(1, &M.cache[i].tex);
    EGLint attrs[] = { EGL_IMAGE_PRESERVED_KHR, EGL_TRUE, EGL_NONE };
    M.cache[i].hb = hb;
    M.cache[i].image = M.create_image(eglGetCurrentDisplay(), EGL_NO_CONTEXT, EGL_NATIVE_BUFFER_ANDROID, M.get_client_buffer(hb), attrs);
    if (M.cache[i].image == EGL_NO_IMAGE_KHR) { LOG("eglCreateImageKHR failed: 0x%x", eglGetError()); M.cache[i].hb = NULL; return 0; }
    glBindTexture(GL_TEXTURE_EXTERNAL_OES, M.cache[i].tex);
    M.image_target(GL_TEXTURE_EXTERNAL_OES, (GLeglImageOES)M.cache[i].image);
    glTexParameteri(GL_TEXTURE_EXTERNAL_OES, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
    glTexParameteri(GL_TEXTURE_EXTERNAL_OES, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
    glTexParameteri(GL_TEXTURE_EXTERNAL_OES, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
    glTexParameteri(GL_TEXTURE_EXTERNAL_OES, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
    glBindTexture(GL_TEXTURE_EXTERNAL_OES, 0);
    return M.cache[i].tex;
}

// Call with g_lock held. After the reader was replaced, its old images are gone: forget them without deleting.
static void sync_generation(void)
{
    if (M.generation == D.generation) return;
    M.generation = D.generation;
    memset(M.held, 0, sizeof(M.held));
    cache_clear();
}

static void hold(AImage *img)
{
    if (M.held[HELD - 1]) AImage_delete(M.held[HELD - 1]);
    memmove(&M.held[1], &M.held[0], sizeof(AImage *) * (HELD - 1));
    M.held[0] = img;
}

bool dec_update(DecFrame *out)
{
    if (!M.create_image) {
        M.get_client_buffer = (PFNEGLGETNATIVECLIENTBUFFERANDROIDPROC)eglGetProcAddress("eglGetNativeClientBufferANDROID");
        M.create_image = (PFNEGLCREATEIMAGEKHRPROC)eglGetProcAddress("eglCreateImageKHR");
        M.destroy_image = (PFNEGLDESTROYIMAGEKHRPROC)eglGetProcAddress("eglDestroyImageKHR");
        M.image_target = (PFNGLEGLIMAGETARGETTEXTURE2DOESPROC)eglGetProcAddress("glEGLImageTargetTexture2DOES");
        if (!M.get_client_buffer || !M.create_image || !M.image_target) { LOG("EGL image extensions missing"); return false; }
    }
    pthread_mutex_lock(&g_lock);
    sync_generation();
    AImage *img = NULL;
    if (!D.reader || AImageReader_acquireLatestImage(D.reader, &img) != AMEDIA_OK || !img) {
        pthread_mutex_unlock(&g_lock);
        return false;
    }
    int64_t ts = 0;
    AImage_getTimestamp(img, &ts);
    uint64_t seq = (uint64_t)(ts / 1000);  // the presentation time in us is the sequence number
    D.n_acquired++;
    if (seq + RING <= D.seq || seq > D.seq) {
        if (D.n_bad_ts++ < 5) LOG("image timestamp %lld does not match a frame (last %llu)", (long long)ts, (unsigned long long)D.seq);
        AImage_delete(img);
        pthread_mutex_unlock(&g_lock);
        return false;
    }
    out->info = D.info[seq % RING];
    out->received = D.received[seq % RING];
    out->decoded = D.decoded[seq % RING];
    out->seq = seq;
    hold(img);
    pthread_mutex_unlock(&g_lock);

    AHardwareBuffer *hb = NULL;
    AImage_getHardwareBuffer(img, &hb);
    if (!hb) return false;
    AHardwareBuffer_Desc desc;
    AHardwareBuffer_describe(hb, &desc);
    AImageCropRect crop = { 0, 0, (int32_t)desc.width, (int32_t)desc.height };
    AImage_getCropRect(img, &crop);
    out->u_scale = (float)crop.right / (float)desc.width;
    out->v_scale = (float)crop.bottom / (float)desc.height;
    out->tex = texture_for(hb);
    return out->tex != 0;
}

void dec_drain(void)
{
    pthread_mutex_lock(&g_lock);
    sync_generation();
    AImage *img = NULL;
    if (D.reader && AImageReader_acquireLatestImage(D.reader, &img) == AMEDIA_OK && img) hold(img);
    pthread_mutex_unlock(&g_lock);
}

void dec_log_status(void)
{
    LOG("status: net %s, input %s, output %s (callbacks in %u, out %u); video received %u, queued %u, decoded %u, acquired %u, waiting for IDR %u, dropped %u, bad timestamps %u",
        g_net_phase, g_dec_phase, g_out_phase, g_n_inputs_cb, g_n_outputs_cb, D.n_received, D.n_queued, D.n_decoded, D.n_acquired, D.n_skipped_idr, D.dropped, D.n_bad_ts);
}
