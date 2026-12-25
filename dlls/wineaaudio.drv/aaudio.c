/*
 * AAudio driver (unixlib)
 *
 * Copyright 2011 Andrew Eikum for CodeWeavers
 *           2022 Huw Davies
 *
 * This library is free software; you can redistribute it and/or
 * modify it under the terms of the GNU Lesser General Public
 * License as published by the Free Software Foundation; either
 * version 2.1 of the License, or (at your option) any later version.
 *
 * This library is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the GNU
 * Lesser General Public License for more details.
 *
 * You should have received a copy of the GNU Lesser General Public
 * License along with this library; if not, write to the Free Software
 * Foundation, Inc., 51 Franklin St, Fifth Floor, Boston, MA 02110-1301, USA
 */

#if 0
#pragma makedep unix
#endif

#include <stdarg.h>
#include <pthread.h>
#include <aaudio/AAudio.h>

#include "ntstatus.h"
#include "winternl.h"
#include "initguid.h"
#include "audioclient.h"
#include "mmddk.h"

#include "wine/debug.h"
#include "wine/unixlib.h"

#include "../mmdevapi/unixlib.h"

struct aaudio_stream
{
    WAVEFORMATEX *fmt;
    EDataFlow flow;
    UINT flags;
    AUDCLNT_SHAREMODE share;
    HANDLE event;
    HANDLE timer_thread;

    AAudioStream *dev;

    BOOL playing, mute, please_quit;
    UINT64 written_frames, last_pos_frames;
    UINT32 period_frames, bufsize_frames, held_frames, tmp_buffer_frames, in_dev_frames;
    UINT32 lcl_offs_frames; /* offs into local_buffer where valid data starts */
    UINT32 dev_queue_frames; /* the device's buffer size; it starts playing once this many are queued */
    BOOL dev_primed; /* the device's buffer was filled since it was opened, flushed or last stalled */
    INT64 dev_read_frames; /* the device's read position at the last pass */
    UINT32 dev_idle_frames; /* how long that position has stood still */
    REFERENCE_TIME period;

    BYTE *local_buffer, *tmp_buffer;
    INT32 getbuf_last; /* <0 when using tmp_buffer */

    pthread_mutex_t lock;
};

WINE_DEFAULT_DEBUG_CHANNEL(aaudio);

static const REFERENCE_TIME def_period = 100000;
static const REFERENCE_TIME min_period = 50000;

static ULONG_PTR zero_bits = 0;

static NTSTATUS aaudio_not_implemented(void *args)
{
    return STATUS_SUCCESS;
}

/* copied from kernelbase */
static int muldiv( int a, int b, int c )
{
    LONGLONG ret;

    if (!c) return -1;

    /* We want to deal with a positive divisor to simplify the logic. */
    if (c < 0)
    {
        a = -a;
        c = -c;
    }

    /* If the result is positive, we "add" to round. else, we subtract to round. */
    if ((a < 0 && b < 0) || (a >= 0 && b >= 0))
        ret = (((LONGLONG)a * b) + (c / 2)) / c;
    else
        ret = (((LONGLONG)a * b) - (c / 2)) / c;

    if (ret > 2147483647 || ret < -2147483647) return -1;
    return ret;
}

static void aaudio_lock(struct aaudio_stream *stream)
{
    pthread_mutex_lock(&stream->lock);
}

static void aaudio_unlock(struct aaudio_stream *stream)
{
    pthread_mutex_unlock(&stream->lock);
}

static NTSTATUS aaudio_unlock_result(struct aaudio_stream *stream,
                                  HRESULT *result, HRESULT value)
{
    *result = value;
    aaudio_unlock(stream);
    return STATUS_SUCCESS;
}

static struct aaudio_stream *handle_get_stream(stream_handle h)
{
    return (struct aaudio_stream *)(UINT_PTR)h;
}

static NTSTATUS aaudio_test_connect(void *args)
{
    struct test_connect_params *params = args;
    AAudioStreamBuilder *builder;

    if (AAudio_createStreamBuilder(&builder) != AAUDIO_OK)
    {
        TRACE("Priority_Unavailable: no stream builder\n");
        params->priority = Priority_Unavailable;
        return STATUS_SUCCESS;
    }
    AAudioStreamBuilder_delete(builder);
    params->priority = Priority_Preferred;
    return STATUS_SUCCESS;
}

/* dst must be large enough to hold devnode */
static NTSTATUS aaudio_get_endpoint_ids(void *args)
{
    static const WCHAR name[] = {'A','n','d','r','o','i','d',' ','a','u','d','i','o',0};
    static const char device[] = "default";
    struct get_endpoint_ids_params *params = args;
    unsigned int needed, offset;

    params->default_idx = 0;
    /* Recording needs the host app's RECORD_AUDIO permission, which it does not ask for */
    if (params->flow != eRender)
    {
        params->num = 0;
        params->result = S_OK;
        return STATUS_SUCCESS;
    }

    offset = sizeof(*params->endpoints);
    needed = offset + sizeof(name) + ((sizeof(device) + 1) & ~1);
    params->num = 1;
    if (needed > params->size)
    {
        params->size = needed;
        params->result = HRESULT_FROM_WIN32(ERROR_INSUFFICIENT_BUFFER);
        return STATUS_SUCCESS;
    }
    params->endpoints[0].name = offset;
    memcpy((char *)params->endpoints + offset, name, sizeof(name));
    offset += sizeof(name);
    params->endpoints[0].device = offset;
    memcpy((char *)params->endpoints + offset, device, sizeof(device));
    params->result = S_OK;
    return STATUS_SUCCESS;
}

static aaudio_format_t get_aaudio_format(const WAVEFORMATEX *fmt)
{
    const WAVEFORMATEXTENSIBLE *fmtex = (const WAVEFORMATEXTENSIBLE *)fmt;
    BOOL pcm = fmt->wFormatTag == WAVE_FORMAT_PCM ||
               (fmt->wFormatTag == WAVE_FORMAT_EXTENSIBLE &&
                IsEqualGUID(&fmtex->SubFormat, &KSDATAFORMAT_SUBTYPE_PCM));
    BOOL flt = fmt->wFormatTag == WAVE_FORMAT_IEEE_FLOAT ||
               (fmt->wFormatTag == WAVE_FORMAT_EXTENSIBLE &&
                IsEqualGUID(&fmtex->SubFormat, &KSDATAFORMAT_SUBTYPE_IEEE_FLOAT));

    if (fmt->wFormatTag == WAVE_FORMAT_EXTENSIBLE && fmt->wBitsPerSample != fmtex->Samples.wValidBitsPerSample)
        return AAUDIO_FORMAT_INVALID;
    if (pcm && fmt->wBitsPerSample == 16) return AAUDIO_FORMAT_PCM_I16;
    if (pcm && fmt->wBitsPerSample == 24) return AAUDIO_FORMAT_PCM_I24_PACKED;
    if (pcm && fmt->wBitsPerSample == 32) return AAUDIO_FORMAT_PCM_I32;
    if (flt && fmt->wBitsPerSample == 32) return AAUDIO_FORMAT_PCM_FLOAT;
    return AAUDIO_FORMAT_INVALID;
}

static HRESULT check_format(AUDCLNT_SHAREMODE share, const WAVEFORMATEX *fmt)
{
    const WAVEFORMATEXTENSIBLE *fmtex = (const WAVEFORMATEXTENSIBLE *)fmt;

    if (get_aaudio_format(fmt) == AAUDIO_FORMAT_INVALID)
        return AUDCLNT_E_UNSUPPORTED_FORMAT;
    if (fmt->wFormatTag == WAVE_FORMAT_EXTENSIBLE &&
            (fmtex->Format.nAvgBytesPerSec == 0 ||
             fmtex->Format.nBlockAlign == 0 ||
             fmtex->Samples.wValidBitsPerSample > fmtex->Format.wBitsPerSample))
        return E_INVALIDARG;
    if (fmt->nChannels == 0 || fmt->nChannels > 8 || !fmt->nSamplesPerSec)
        return AUDCLNT_E_UNSUPPORTED_FORMAT;
    if (fmt->nBlockAlign != fmt->nChannels * fmt->wBitsPerSample / 8 ||
            fmt->nAvgBytesPerSec != fmt->nBlockAlign * fmt->nSamplesPerSec)
        return S_FALSE;
    if (share == AUDCLNT_SHAREMODE_EXCLUSIVE && fmt->wFormatTag == WAVE_FORMAT_EXTENSIBLE &&
            (fmtex->dwChannelMask == 0 || fmtex->dwChannelMask & SPEAKER_RESERVED))
        return S_FALSE;
    return S_OK;
}

/* AAudio converts rate and channels in shared mode, so any checked format opens as asked */
static aaudio_result_t open_device(struct aaudio_stream *stream)
{
    AAudioStreamBuilder *builder;
    aaudio_result_t res;

    if ((res = AAudio_createStreamBuilder(&builder)) != AAUDIO_OK) return res;
    AAudioStreamBuilder_setDirection(builder, AAUDIO_DIRECTION_OUTPUT);
    AAudioStreamBuilder_setSharingMode(builder, AAUDIO_SHARING_MODE_SHARED);
    AAudioStreamBuilder_setUsage(builder, AAUDIO_USAGE_GAME);
    AAudioStreamBuilder_setPerformanceMode(builder, AAUDIO_PERFORMANCE_MODE_LOW_LATENCY);
    AAudioStreamBuilder_setSampleRate(builder, stream->fmt->nSamplesPerSec);
    AAudioStreamBuilder_setChannelCount(builder, stream->fmt->nChannels);
    AAudioStreamBuilder_setFormat(builder, get_aaudio_format(stream->fmt));
    res = AAudioStreamBuilder_openStream(builder, &stream->dev);
    AAudioStreamBuilder_delete(builder);
    if (res != AAUDIO_OK)
    {
        WARN("openStream failed: %s\n", AAudio_convertResultToText(res));
        stream->dev = NULL;
        return res;
    }
    TRACE("opened %u Hz, %u channels, format %d, %d frames per burst, buffer %d of %d frames\n",
          AAudioStream_getSampleRate(stream->dev), AAudioStream_getChannelCount(stream->dev),
          AAudioStream_getFormat(stream->dev), AAudioStream_getFramesPerBurst(stream->dev),
          AAudioStream_getBufferSizeInFrames(stream->dev), AAudioStream_getBufferCapacityInFrames(stream->dev));
    return AAUDIO_OK;
}

/* The device keeps three periods queued, or the one burst it moves at a time when that is longer */
static void size_device_buffer(struct aaudio_stream *stream)
{
    aaudio_result_t res = AAudioStream_setBufferSizeInFrames(stream->dev, stream->period_frames * 3);
    if (res < 0)
        WARN("setBufferSizeInFrames failed: %s\n", AAudio_convertResultToText(res));
    stream->dev_queue_frames = AAudioStream_getBufferSizeInFrames(stream->dev);
    TRACE("device buffer %u frames\n", stream->dev_queue_frames);
}

static UINT get_channel_mask(unsigned int channels)
{
    switch(channels){
    case 0:
        return 0;
    case 1:
        return KSAUDIO_SPEAKER_MONO;
    case 2:
        return KSAUDIO_SPEAKER_STEREO;
    case 3:
        return KSAUDIO_SPEAKER_STEREO | SPEAKER_LOW_FREQUENCY;
    case 4:
        return KSAUDIO_SPEAKER_QUAD;    /* not _SURROUND */
    case 5:
        return KSAUDIO_SPEAKER_QUAD | SPEAKER_LOW_FREQUENCY;
    case 6:
        return KSAUDIO_SPEAKER_5POINT1; /* not 5POINT1_SURROUND */
    case 7:
        return KSAUDIO_SPEAKER_5POINT1 | SPEAKER_BACK_CENTER;
    case 8:
        return KSAUDIO_SPEAKER_7POINT1_SURROUND; /* Vista deprecates 7POINT1 */
    }
    FIXME("Unknown speaker configuration: %u\n", channels);
    return 0;
}

static WAVEFORMATEXTENSIBLE *clone_format(const WAVEFORMATEX *fmt)
{
    WAVEFORMATEXTENSIBLE *ret;
    size_t size;

    if(fmt->wFormatTag == WAVE_FORMAT_EXTENSIBLE)
        size = sizeof(WAVEFORMATEXTENSIBLE);
    else
        size = sizeof(WAVEFORMATEX);

    ret = malloc(size);
    if(!ret)
        return NULL;

    memcpy(ret, fmt, size);

    ret->Format.cbSize = size - sizeof(WAVEFORMATEX);

    return ret;
}

static NTSTATUS aaudio_create_stream(void *args)
{
    struct create_stream_params *params = args;
    WAVEFORMATEXTENSIBLE *fmtex;
    struct aaudio_stream *stream;
    SIZE_T size;

    if (params->flow != eRender)
    {
        params->result = AUDCLNT_E_DEVICE_INVALIDATED;
        return STATUS_SUCCESS;
    }

    params->result = check_format(params->share, params->fmt);
    if (FAILED(params->result))
        return STATUS_SUCCESS;

    stream = calloc(1, sizeof(*stream));
    if (!stream)
    {
        params->result = E_OUTOFMEMORY;
        return STATUS_SUCCESS;
    }

    stream->flow = params->flow;
    pthread_mutex_init(&stream->lock, NULL);

    fmtex = clone_format(params->fmt);
    if (!fmtex)
    {
        params->result = E_OUTOFMEMORY;
        goto exit;
    }
    stream->fmt = &fmtex->Format;

    if (open_device(stream) != AAUDIO_OK)
    {
        params->result = AUDCLNT_E_DEVICE_INVALIDATED;
        goto exit;
    }

    stream->period = params->period;
    stream->period_frames = muldiv(params->fmt->nSamplesPerSec, params->period, 10000000);
    if (stream->period_frames == 0)
    {
        params->result = E_INVALIDARG;
        goto exit;
    }

    size_device_buffer(stream);

    /* the game's buffer holds a full device buffer and a period, or the device never starts */
    stream->bufsize_frames = max(muldiv(params->duration, params->fmt->nSamplesPerSec, 10000000),
                                 stream->dev_queue_frames + stream->period_frames);
    if (params->share == AUDCLNT_SHAREMODE_EXCLUSIVE)
        stream->bufsize_frames -= stream->bufsize_frames % stream->period_frames;
    size = stream->bufsize_frames * params->fmt->nBlockAlign;
    if (NtAllocateVirtualMemory(GetCurrentProcess(), (void **)&stream->local_buffer, zero_bits,
                                &size, MEM_COMMIT, PAGE_READWRITE))
    {
        params->result = E_OUTOFMEMORY;
        goto exit;
    }

    stream->share = params->share;
    stream->flags = params->flags;

exit:
    if (FAILED(params->result))
    {
        if (stream->dev) AAudioStream_close(stream->dev);
        if (stream->local_buffer)
        {
            size = 0;
            NtFreeVirtualMemory(GetCurrentProcess(), (void **)&stream->local_buffer, &size, MEM_RELEASE);
        }
        pthread_mutex_destroy(&stream->lock);
        free(stream->fmt);
        free(stream);
    }
    else
    {
        *params->channel_count = params->fmt->nChannels;
        *params->stream = (stream_handle)(UINT_PTR)stream;
    }

    return STATUS_SUCCESS;
}

static NTSTATUS aaudio_release_stream(void *args)
{
    struct release_stream_params *params = args;
    struct aaudio_stream *stream = handle_get_stream(params->stream);
    SIZE_T size;

    if(stream->timer_thread){
        stream->please_quit = TRUE;
        NtWaitForSingleObject(stream->timer_thread, FALSE, NULL);
        NtClose(stream->timer_thread);
    }

    if(stream->dev) AAudioStream_close(stream->dev);
    if(stream->local_buffer){
        size = 0;
        NtFreeVirtualMemory(GetCurrentProcess(), (void **)&stream->local_buffer, &size, MEM_RELEASE);
    }
    if(stream->tmp_buffer){
        size = 0;
        NtFreeVirtualMemory(GetCurrentProcess(), (void **)&stream->tmp_buffer, &size, MEM_RELEASE);
    }
    free(stream->fmt);
    pthread_mutex_destroy(&stream->lock);
    free(stream);

    params->result = S_OK;
    return STATUS_SUCCESS;
}

static void silence_buffer(struct aaudio_stream *stream, BYTE *buffer, UINT32 frames)
{
    WAVEFORMATEXTENSIBLE *fmtex = (WAVEFORMATEXTENSIBLE*)stream->fmt;
    if((stream->fmt->wFormatTag == WAVE_FORMAT_PCM ||
            (stream->fmt->wFormatTag == WAVE_FORMAT_EXTENSIBLE &&
             IsEqualGUID(&fmtex->SubFormat, &KSDATAFORMAT_SUBTYPE_PCM))) &&
            stream->fmt->wBitsPerSample == 8)
        memset(buffer, 128, frames * stream->fmt->nBlockAlign);
    else
        memset(buffer, 0, frames * stream->fmt->nBlockAlign);
}

/* A device lost to a route change (headphones, Bluetooth) is reopened with the stream's format */
static void reopen_device(struct aaudio_stream *stream)
{
    AAudioStream_close(stream->dev);
    stream->dev = NULL;
    stream->in_dev_frames = 0;
    stream->dev_primed = FALSE;
    if (open_device(stream) != AAUDIO_OK) return;
    size_device_buffer(stream);
    if (stream->playing) AAudioStream_requestStart(stream->dev);
}

/* The frames the device took, or an error once a lost device has been reopened */
static aaudio_result_t write_device(struct aaudio_stream *stream, const void *buf, UINT32 frames)
{
    aaudio_result_t written = AAudioStream_write(stream->dev, buf, frames, 0);

    if (written == AAUDIO_ERROR_DISCONNECTED)
    {
        WARN("device disconnected, reopening\n");
        reopen_device(stream);
    }
    else if (written < 0)
        WARN("write failed: %s\n", AAudio_convertResultToText(written));
    return written;
}

static BOOL write_silence(struct aaudio_stream *stream, UINT32 frames)
{
    static const BYTE silence[8192];
    UINT32 count, max_frames = sizeof(silence) / stream->fmt->nBlockAlign;
    aaudio_result_t written;

    TRACE("%u frames\n", frames);
    for (; frames; frames -= written)
    {
        count = min(frames, max_frames);
        if ((written = write_device(stream, silence, count)) < 0) return FALSE;
        if (written < count) break;
    }
    return TRUE;
}

/* Android disables a track after an underrun; its read position then stands still. Called once a period. */
static void check_device_stall(struct aaudio_stream *stream)
{
    INT64 read_frames;

    if (!stream->dev) return;

    read_frames = AAudioStream_getFramesRead(stream->dev);
    if (read_frames != stream->dev_read_frames)
        stream->dev_idle_frames = 0;
    else
        stream->dev_idle_frames += stream->period_frames;
    stream->dev_read_frames = read_frames;

    if (stream->dev_idle_frames > stream->dev_queue_frames)
    {
        stream->dev_primed = FALSE;
        stream->dev_idle_frames = 0;
    }
}

static void aaudio_write_data(struct aaudio_stream *stream)
{
    UINT32 queued, in_dev_frames, write_limit, write_offs_frames, new_frames, to_write_frames;
    INT64 dev_frames;
    aaudio_result_t written;
    SIZE_T advanced;
    BYTE *buf;

    if (!stream->dev) return;

    dev_frames = AAudioStream_getFramesWritten(stream->dev) - AAudioStream_getFramesRead(stream->dev);
    queued = max(dev_frames, 0);
    /* silence queued ahead of the game's frames plays first */
    in_dev_frames = min(queued, stream->in_dev_frames);

    /* frames the device has played since the last pass leave the local buffer */
    advanced = stream->in_dev_frames - in_dev_frames;
    if (advanced > stream->held_frames)
        advanced = stream->held_frames;
    stream->lcl_offs_frames += advanced;
    stream->lcl_offs_frames %= stream->bufsize_frames;
    stream->held_frames -= advanced;
    stream->in_dev_frames = in_dev_frames;

    if (queued >= stream->dev_queue_frames)
        return;
    write_limit = stream->dev_queue_frames - queued;
    new_frames = min(stream->held_frames - stream->in_dev_frames, write_limit);

    /* a track starts, or starts again after a stall, only once its buffer is full */
    if (!stream->dev_primed)
    {
        if (!new_frames) return;
        if (!write_silence(stream, write_limit - new_frames)) return;
        stream->dev_primed = TRUE;
    }

    write_offs_frames = (stream->lcl_offs_frames + stream->in_dev_frames) % stream->bufsize_frames;
    while (new_frames)
    {
        to_write_frames = min(new_frames, stream->bufsize_frames - write_offs_frames);
        buf = stream->local_buffer + write_offs_frames * stream->fmt->nBlockAlign;
        if (stream->mute)
            silence_buffer(stream, buf, to_write_frames);

        if ((written = write_device(stream, buf, to_write_frames)) < 0) return;
        stream->in_dev_frames += written;
        if (written < to_write_frames) return;
        new_frames -= written;
        write_offs_frames = (write_offs_frames + written) % stream->bufsize_frames;
    }
}

static void aaudio_timer_loop(void *args)
{
    struct aaudio_stream *stream = args;
    LARGE_INTEGER delay, now, next;
    int adjust;

    aaudio_lock(stream);

    delay.QuadPart = -stream->period;
    NtQueryPerformanceCounter(&now, NULL);
    next.QuadPart = now.QuadPart + stream->period;

    while(!stream->please_quit){
        if(stream->playing){
            check_device_stall(stream);
            if(stream->held_frames)
                aaudio_write_data(stream);
        }
        if(stream->event)
            NtSetEvent(stream->event, NULL);
        aaudio_unlock(stream);

        NtDelayExecution(FALSE, &delay);

        aaudio_lock(stream);
        NtQueryPerformanceCounter(&now, NULL);
        adjust = next.QuadPart - now.QuadPart;
        if(adjust > stream->period / 2)
            adjust = stream->period / 2;
        else if(adjust < -stream->period / 2)
            adjust = -stream->period / 2;
        delay.QuadPart = -(stream->period + adjust);
        next.QuadPart += stream->period;
    }

    aaudio_unlock(stream);
}

static NTSTATUS aaudio_start(void *args)
{
    struct start_params *params = args;
    struct aaudio_stream *stream = handle_get_stream(params->stream);
    static const WCHAR name[] = {'a','u','d','i','o','_','c','l','i','e','n','t','_','t','i','m','e','r',0};

    aaudio_lock(stream);

    if((stream->flags & AUDCLNT_STREAMFLAGS_EVENTCALLBACK) && !stream->event)
        return aaudio_unlock_result(stream, &params->result, AUDCLNT_E_EVENTHANDLE_NOT_SET);

    if(stream->playing)
        return aaudio_unlock_result(stream, &params->result, AUDCLNT_E_NOT_STOPPED);

    if(stream->dev)
    {
        aaudio_result_t result = AAudioStream_requestStart(stream->dev);
        if (result != AAUDIO_OK)
            ERR("start failed: %s\n", AAudio_convertResultToText(result));
        TRACE("started, state %d\n", AAudioStream_getState(stream->dev));
    }
    stream->playing = TRUE;
    if (!stream->timer_thread) create_unix_thread( &stream->timer_thread, name, aaudio_timer_loop, stream );

    return aaudio_unlock_result(stream, &params->result, S_OK);
}

static NTSTATUS aaudio_stop(void *args)
{
    struct stop_params *params = args;
    struct aaudio_stream *stream = handle_get_stream(params->stream);

    aaudio_lock(stream);

    if(!stream->playing)
        return aaudio_unlock_result(stream, &params->result, S_FALSE);

    if(stream->dev)
        AAudioStream_requestPause(stream->dev);
    stream->playing = FALSE;

    return aaudio_unlock_result(stream, &params->result, S_OK);
}

static NTSTATUS aaudio_reset(void *args)
{
    struct reset_params *params = args;
    struct aaudio_stream *stream = handle_get_stream(params->stream);

    aaudio_lock(stream);

    if(stream->playing)
        return aaudio_unlock_result(stream, &params->result, AUDCLNT_E_NOT_STOPPED);

    if(stream->getbuf_last)
        return aaudio_unlock_result(stream, &params->result, AUDCLNT_E_BUFFER_OPERATION_PENDING);

    if(stream->flow == eRender){
        stream->written_frames = 0;
        stream->last_pos_frames = 0;
    }else{
        stream->written_frames += stream->held_frames;
    }
    if(stream->dev)
        AAudioStream_requestFlush(stream->dev);
    stream->held_frames = 0;
    stream->lcl_offs_frames = 0;
    stream->in_dev_frames = 0;
    stream->dev_primed = FALSE;

    return aaudio_unlock_result(stream, &params->result, S_OK);
}

static NTSTATUS aaudio_get_render_buffer(void *args)
{
    struct get_render_buffer_params *params = args;
    struct aaudio_stream *stream = handle_get_stream(params->stream);
    UINT32 write_pos, frames = params->frames;
    BYTE **data = params->data;
    SIZE_T size;

    aaudio_lock(stream);

    if(stream->getbuf_last)
        return aaudio_unlock_result(stream, &params->result, AUDCLNT_E_OUT_OF_ORDER);

    if(!frames)
        return aaudio_unlock_result(stream, &params->result, S_OK);

    if(stream->held_frames + frames > stream->bufsize_frames)
        return aaudio_unlock_result(stream, &params->result, AUDCLNT_E_BUFFER_TOO_LARGE);

    write_pos =
        (stream->lcl_offs_frames + stream->held_frames) % stream->bufsize_frames;
    if(write_pos + frames > stream->bufsize_frames){
        if(stream->tmp_buffer_frames < frames){
            if(stream->tmp_buffer){
                size = 0;
                NtFreeVirtualMemory(GetCurrentProcess(), (void **)&stream->tmp_buffer, &size, MEM_RELEASE);
                stream->tmp_buffer = NULL;
            }
            size = frames * stream->fmt->nBlockAlign;
            if(NtAllocateVirtualMemory(GetCurrentProcess(), (void **)&stream->tmp_buffer, zero_bits,
                                       &size, MEM_COMMIT, PAGE_READWRITE)){
                stream->tmp_buffer_frames = 0;
                return aaudio_unlock_result(stream, &params->result, E_OUTOFMEMORY);
            }
            stream->tmp_buffer_frames = frames;
        }
        *data = stream->tmp_buffer;
        stream->getbuf_last = -frames;
    }else{
        *data = stream->local_buffer + write_pos * stream->fmt->nBlockAlign;
        stream->getbuf_last = frames;
    }

    silence_buffer(stream, *data, frames);

    return aaudio_unlock_result(stream, &params->result, S_OK);
}

static void aaudio_wrap_buffer(struct aaudio_stream *stream, BYTE *buffer, UINT32 written_frames)
{
    UINT32 write_offs_frames =
        (stream->lcl_offs_frames + stream->held_frames) % stream->bufsize_frames;
    UINT32 write_offs_bytes = write_offs_frames * stream->fmt->nBlockAlign;
    UINT32 chunk_frames = stream->bufsize_frames - write_offs_frames;
    UINT32 chunk_bytes = chunk_frames * stream->fmt->nBlockAlign;
    UINT32 written_bytes = written_frames * stream->fmt->nBlockAlign;

    if(written_bytes <= chunk_bytes){
        memcpy(stream->local_buffer + write_offs_bytes, buffer, written_bytes);
    }else{
        memcpy(stream->local_buffer + write_offs_bytes, buffer, chunk_bytes);
        memcpy(stream->local_buffer, buffer + chunk_bytes,
                written_bytes - chunk_bytes);
    }
}

static NTSTATUS aaudio_release_render_buffer(void *args)
{
    struct release_render_buffer_params *params = args;
    struct aaudio_stream *stream = handle_get_stream(params->stream);
    UINT32 written_frames = params->written_frames;
    UINT flags = params->flags;
    BYTE *buffer;

    aaudio_lock(stream);

    if(!written_frames){
        stream->getbuf_last = 0;
        return aaudio_unlock_result(stream, &params->result, S_OK);
    }

    if(!stream->getbuf_last)
        return aaudio_unlock_result(stream, &params->result, AUDCLNT_E_OUT_OF_ORDER);

    if(written_frames > (stream->getbuf_last >= 0 ? stream->getbuf_last : -stream->getbuf_last))
        return aaudio_unlock_result(stream, &params->result, AUDCLNT_E_INVALID_SIZE);

    if(stream->getbuf_last >= 0)
        buffer = stream->local_buffer + stream->fmt->nBlockAlign *
          ((stream->lcl_offs_frames + stream->held_frames) % stream->bufsize_frames);
    else
        buffer = stream->tmp_buffer;

    if(flags & AUDCLNT_BUFFERFLAGS_SILENT)
        silence_buffer(stream, buffer, written_frames);

    if(stream->getbuf_last < 0)
        aaudio_wrap_buffer(stream, buffer, written_frames);

    stream->held_frames += written_frames;
    stream->written_frames += written_frames;
    stream->getbuf_last = 0;

    /* a client that keeps little queued cannot wait for the timer's next pass */
    if(stream->playing)
        aaudio_write_data(stream);

    return aaudio_unlock_result(stream, &params->result, S_OK);
}

static NTSTATUS aaudio_get_capture_buffer(void *args)
{
    struct get_capture_buffer_params *params = args;

    params->result = AUDCLNT_E_WRONG_ENDPOINT_TYPE;
    return STATUS_SUCCESS;
}

static NTSTATUS aaudio_release_capture_buffer(void *args)
{
    struct release_capture_buffer_params *params = args;

    params->result = AUDCLNT_E_WRONG_ENDPOINT_TYPE;
    return STATUS_SUCCESS;
}

static NTSTATUS aaudio_is_format_supported(void *args)
{
    struct is_format_supported_params *params = args;

    params->result = params->flow == eRender ? check_format(params->share, params->fmt_in)
                                             : AUDCLNT_E_DEVICE_INVALIDATED;
    return STATUS_SUCCESS;
}

static NTSTATUS aaudio_get_mix_format(void *args)
{
    struct get_mix_format_params *params = args;
    WAVEFORMATEXTENSIBLE *fmt = params->fmt;
    AAudioStreamBuilder *builder;
    AAudioStream *probe;
    int32_t rate = 48000, channels = 2;

    if (params->flow != eRender)
    {
        params->result = params->flow == eCapture ? AUDCLNT_E_DEVICE_INVALIDATED : E_UNEXPECTED;
        return STATUS_SUCCESS;
    }

    /* the device's own rate, so shared streams need no resampling */
    if (AAudio_createStreamBuilder(&builder) == AAUDIO_OK)
    {
        AAudioStreamBuilder_setDirection(builder, AAUDIO_DIRECTION_OUTPUT);
        AAudioStreamBuilder_setUsage(builder, AAUDIO_USAGE_GAME);
        AAudioStreamBuilder_setFormat(builder, AAUDIO_FORMAT_PCM_FLOAT);
        if (AAudioStreamBuilder_openStream(builder, &probe) == AAUDIO_OK)
        {
            rate = AAudioStream_getSampleRate(probe);
            channels = AAudioStream_getChannelCount(probe);
            AAudioStream_close(probe);
        }
        AAudioStreamBuilder_delete(builder);
    }
    if (channels < 1 || channels > 8) channels = 2;

    fmt->Format.wFormatTag = WAVE_FORMAT_EXTENSIBLE;
    fmt->Format.wBitsPerSample = 32;
    fmt->SubFormat = KSDATAFORMAT_SUBTYPE_IEEE_FLOAT;
    fmt->Format.nChannels = channels;
    fmt->Format.nSamplesPerSec = rate;
    fmt->dwChannelMask = get_channel_mask(channels);
    fmt->Format.nBlockAlign = (fmt->Format.wBitsPerSample * fmt->Format.nChannels) / 8;
    fmt->Format.nAvgBytesPerSec = fmt->Format.nSamplesPerSec * fmt->Format.nBlockAlign;
    fmt->Samples.wValidBitsPerSample = fmt->Format.wBitsPerSample;
    fmt->Format.cbSize = sizeof(WAVEFORMATEXTENSIBLE) - sizeof(WAVEFORMATEX);

    params->result = S_OK;
    return STATUS_SUCCESS;
}

static NTSTATUS aaudio_get_device_period(void *args)
{
    struct get_device_period_params *params = args;

    if (params->def_period)
        *params->def_period = def_period;
    if (params->min_period)
        *params->min_period = min_period;

    params->result = S_OK;

    return STATUS_SUCCESS;
}

static NTSTATUS aaudio_get_buffer_size(void *args)
{
    struct get_buffer_size_params *params = args;
    struct aaudio_stream *stream = handle_get_stream(params->stream);

    aaudio_lock(stream);

    *params->frames = stream->bufsize_frames;

    return aaudio_unlock_result(stream, &params->result, S_OK);
}

static NTSTATUS aaudio_get_latency(void *args)
{
    struct get_latency_params *params = args;
    struct aaudio_stream *stream = handle_get_stream(params->stream);

    aaudio_lock(stream);

    /* pretend we process audio in Period chunks, so max latency includes
     * the period time.  Some native machines add .6666ms in shared mode.
     * DirectSound keeps three times this queued, which has to fill the device's
     * buffer: a phone's mixer takes 40 ms at a time and plays gaps otherwise. */
    *params->latency = max(stream->period, muldiv(stream->dev_queue_frames, 10000000, stream->fmt->nSamplesPerSec * 3)) + 6666;

    return aaudio_unlock_result(stream, &params->result, S_OK);
}

static NTSTATUS aaudio_get_current_padding(void *args)
{
    struct get_current_padding_params *params = args;
    struct aaudio_stream *stream = handle_get_stream(params->stream);

    aaudio_lock(stream);

    *params->padding = stream->held_frames;

    return aaudio_unlock_result(stream, &params->result, S_OK);
}

static NTSTATUS aaudio_get_next_packet_size(void *args)
{
    struct get_next_packet_size_params *params = args;
    struct aaudio_stream *stream = handle_get_stream(params->stream);
    UINT32 *frames = params->frames;

    aaudio_lock(stream);

    *frames = stream->held_frames < stream->period_frames ? 0 : stream->period_frames;

    return aaudio_unlock_result(stream, &params->result, S_OK);
}

static NTSTATUS aaudio_get_frequency(void *args)
{
    struct get_frequency_params *params = args;
    struct aaudio_stream *stream = handle_get_stream(params->stream);
    UINT64 *freq = params->freq;

    aaudio_lock(stream);

    if(stream->share == AUDCLNT_SHAREMODE_SHARED)
        *freq = (UINT64)stream->fmt->nSamplesPerSec * stream->fmt->nBlockAlign;
    else
        *freq = stream->fmt->nSamplesPerSec;

    return aaudio_unlock_result(stream, &params->result, S_OK);
}

static NTSTATUS aaudio_get_position(void *args)
{
    struct get_position_params *params = args;
    struct aaudio_stream *stream = handle_get_stream(params->stream);
    UINT64 *pos = params->pos, *qpctime = params->qpctime;

    if (params->device) {
        FIXME("Device position reporting not implemented\n");
        params->result = E_NOTIMPL;
        return STATUS_SUCCESS;
    }

    aaudio_lock(stream);

    *pos = stream->written_frames - stream->held_frames;
    if(*pos < stream->last_pos_frames)
        *pos = stream->last_pos_frames;

    stream->last_pos_frames = *pos;

    TRACE("returning: %s\n", wine_dbgstr_longlong(*pos));
    if(stream->share == AUDCLNT_SHAREMODE_SHARED)
        *pos *= stream->fmt->nBlockAlign;

    if(qpctime){
        LARGE_INTEGER stamp;
        NtQueryPerformanceCounter(&stamp, NULL);
        *qpctime = stamp.QuadPart;
    }

    return aaudio_unlock_result(stream, &params->result, S_OK);
}

static NTSTATUS aaudio_set_volumes(void *args)
{
    struct set_volumes_params *params = args;
    struct aaudio_stream *stream = handle_get_stream(params->stream);
    UINT16 i;

    if (params->master_volume) {
        for (i = 0; i < stream->fmt->nChannels; ++i) {
            if (params->master_volume * params->volumes[i] * params->session_volumes[i] != 1.0f) {
                FIXME("Volume control is not implemented\n");
                break;
            }
        }
    }

    aaudio_lock(stream);
    stream->mute = !params->master_volume;
    aaudio_unlock(stream);

    return STATUS_SUCCESS;
}

static NTSTATUS aaudio_set_event_handle(void *args)
{
    struct set_event_handle_params *params = args;
    struct aaudio_stream *stream = handle_get_stream(params->stream);

    aaudio_lock(stream);

    if(!(stream->flags & AUDCLNT_STREAMFLAGS_EVENTCALLBACK))
        return aaudio_unlock_result(stream, &params->result, AUDCLNT_E_EVENTHANDLE_NOT_EXPECTED);

    if (stream->event){
        FIXME("called twice\n");
        return aaudio_unlock_result(stream, &params->result, HRESULT_FROM_WIN32(ERROR_INVALID_NAME));
    }

    stream->event = params->event;

    return aaudio_unlock_result(stream, &params->result, S_OK);
}

static NTSTATUS aaudio_is_started(void *args)
{
    struct is_started_params *params = args;
    struct aaudio_stream *stream = handle_get_stream(params->stream);

    aaudio_lock(stream);

    return aaudio_unlock_result(stream, &params->result, stream->playing ? S_OK : S_FALSE);
}

static NTSTATUS aaudio_get_prop_value(void *args)
{
    struct get_prop_value_params *params = args;

    params->result = E_NOTIMPL;

    return STATUS_SUCCESS;
}

const unixlib_entry_t __wine_unix_call_funcs[] =
{
    aaudio_not_implemented,
    aaudio_not_implemented,
    aaudio_not_implemented,
    aaudio_not_implemented,
    aaudio_get_endpoint_ids,
    aaudio_create_stream,
    aaudio_release_stream,
    aaudio_start,
    aaudio_stop,
    aaudio_reset,
    aaudio_get_render_buffer,
    aaudio_release_render_buffer,
    aaudio_get_capture_buffer,
    aaudio_release_capture_buffer,
    aaudio_is_format_supported,
    aaudio_not_implemented,
    aaudio_get_mix_format,
    aaudio_get_device_period,
    aaudio_get_buffer_size,
    aaudio_get_latency,
    aaudio_get_current_padding,
    aaudio_get_next_packet_size,
    aaudio_get_frequency,
    aaudio_get_position,
    aaudio_set_volumes,
    aaudio_set_event_handle,
    aaudio_not_implemented,
    aaudio_test_connect,
    aaudio_is_started,
    aaudio_get_prop_value,
    aaudio_not_implemented,
    aaudio_not_implemented,
    aaudio_not_implemented,
    aaudio_not_implemented,
    aaudio_not_implemented,
    aaudio_not_implemented,
    aaudio_not_implemented,
};

C_ASSERT(ARRAYSIZE(__wine_unix_call_funcs) == funcs_count);

#ifdef _WIN64

typedef UINT PTR32;

static NTSTATUS aaudio_wow64_process_attach(void *args)
{
    SYSTEM_BASIC_INFORMATION info;

    NtQuerySystemInformation(SystemEmulationBasicInformation, &info, sizeof(info), NULL);
    zero_bits = (ULONG_PTR)info.HighestUserAddress | 0x7fffffff;
    return STATUS_SUCCESS;
}

static NTSTATUS aaudio_wow64_test_connect(void *args)
{
    struct
    {
        PTR32 name;
        enum driver_priority priority;
    } *params32 = args;
    struct test_connect_params params =
    {
        .name = ULongToPtr(params32->name),
    };
    aaudio_test_connect(&params);
    params32->priority = params.priority;
    return STATUS_SUCCESS;
}

static NTSTATUS aaudio_wow64_get_endpoint_ids(void *args)
{
    struct
    {
        EDataFlow flow;
        PTR32 endpoints;
        unsigned int size;
        HRESULT result;
        unsigned int num;
        unsigned int default_idx;
    } *params32 = args;
    struct get_endpoint_ids_params params =
    {
        .flow = params32->flow,
        .endpoints = ULongToPtr(params32->endpoints),
        .size = params32->size
    };
    aaudio_get_endpoint_ids(&params);
    params32->size = params.size;
    params32->result = params.result;
    params32->num = params.num;
    params32->default_idx = params.default_idx;
    return STATUS_SUCCESS;
}

static NTSTATUS aaudio_wow64_create_stream(void *args)
{
    struct
    {
        PTR32 name;
        PTR32 device;
        EDataFlow flow;
        AUDCLNT_SHAREMODE share;
        UINT flags;
        REFERENCE_TIME duration;
        REFERENCE_TIME period;
        PTR32 fmt;
        HRESULT result;
        PTR32 channel_count;
        PTR32 stream;
    } *params32 = args;
    struct create_stream_params params =
    {
        .name = ULongToPtr(params32->name),
        .device = ULongToPtr(params32->device),
        .flow = params32->flow,
        .share = params32->share,
        .flags = params32->flags,
        .duration = params32->duration,
        .period = params32->period,
        .fmt = ULongToPtr(params32->fmt),
        .channel_count = ULongToPtr(params32->channel_count),
        .stream = ULongToPtr(params32->stream)
    };
    aaudio_create_stream(&params);
    params32->result = params.result;
    return STATUS_SUCCESS;
}

static NTSTATUS aaudio_wow64_release_stream(void *args)
{
    struct
    {
        stream_handle stream;
        HRESULT result;
    } *params32 = args;
    struct release_stream_params params =
    {
        .stream = params32->stream,
    };
    aaudio_release_stream(&params);
    params32->result = params.result;
    return STATUS_SUCCESS;
}

static NTSTATUS aaudio_wow64_get_render_buffer(void *args)
{
    struct
    {
        stream_handle stream;
        UINT32 frames;
        HRESULT result;
        PTR32 data;
    } *params32 = args;
    BYTE *data = NULL;
    struct get_render_buffer_params params =
    {
        .stream = params32->stream,
        .frames = params32->frames,
        .data = &data
    };
    aaudio_get_render_buffer(&params);
    params32->result = params.result;
    *(unsigned int *)ULongToPtr(params32->data) = PtrToUlong(data);
    return STATUS_SUCCESS;
}

static NTSTATUS aaudio_wow64_get_capture_buffer(void *args)
{
    struct
    {
        stream_handle stream;
        HRESULT result;
        PTR32 data;
        PTR32 frames;
        PTR32 flags;
        PTR32 devpos;
        PTR32 qpcpos;
    } *params32 = args;
    BYTE *data = NULL;
    struct get_capture_buffer_params params =
    {
        .stream = params32->stream,
        .data = &data,
        .frames = ULongToPtr(params32->frames),
        .flags = ULongToPtr(params32->flags),
        .devpos = ULongToPtr(params32->devpos),
        .qpcpos = ULongToPtr(params32->qpcpos)
    };
    aaudio_get_capture_buffer(&params);
    params32->result = params.result;
    *(unsigned int *)ULongToPtr(params32->data) = PtrToUlong(data);
    return STATUS_SUCCESS;
};

static NTSTATUS aaudio_wow64_is_format_supported(void *args)
{
    struct
    {
        PTR32 device;
        EDataFlow flow;
        AUDCLNT_SHAREMODE share;
        PTR32 fmt_in;
        HRESULT result;
    } *params32 = args;
    struct is_format_supported_params params =
    {
        .device = ULongToPtr(params32->device),
        .flow = params32->flow,
        .share = params32->share,
        .fmt_in = ULongToPtr(params32->fmt_in),
    };
    aaudio_is_format_supported(&params);
    params32->result = params.result;
    return STATUS_SUCCESS;
}

static NTSTATUS aaudio_wow64_get_mix_format(void *args)
{
    struct
    {
        PTR32 device;
        EDataFlow flow;
        PTR32 fmt;
        HRESULT result;
    } *params32 = args;
    struct get_mix_format_params params =
    {
        .device = ULongToPtr(params32->device),
        .flow = params32->flow,
        .fmt = ULongToPtr(params32->fmt)
    };
    aaudio_get_mix_format(&params);
    params32->result = params.result;
    return STATUS_SUCCESS;
}

static NTSTATUS aaudio_wow64_get_device_period(void *args)
{
    struct
    {
        PTR32 device;
        EDataFlow flow;
        HRESULT result;
        PTR32 def_period;
        PTR32 min_period;
    } *params32 = args;
    struct get_device_period_params params =
    {
        .device = ULongToPtr(params32->device),
        .flow = params32->flow,
        .def_period = ULongToPtr(params32->def_period),
        .min_period = ULongToPtr(params32->min_period),
    };
    aaudio_get_device_period(&params);
    params32->result = params.result;
    return STATUS_SUCCESS;
}

static NTSTATUS aaudio_wow64_get_buffer_size(void *args)
{
    struct
    {
        stream_handle stream;
        HRESULT result;
        PTR32 frames;
    } *params32 = args;
    struct get_buffer_size_params params =
    {
        .stream = params32->stream,
        .frames = ULongToPtr(params32->frames)
    };
    aaudio_get_buffer_size(&params);
    params32->result = params.result;
    return STATUS_SUCCESS;
}

static NTSTATUS aaudio_wow64_get_latency(void *args)
{
    struct
    {
        stream_handle stream;
        HRESULT result;
        PTR32 latency;
    } *params32 = args;
    struct get_latency_params params =
    {
        .stream = params32->stream,
        .latency = ULongToPtr(params32->latency)
    };
    aaudio_get_latency(&params);
    params32->result = params.result;
    return STATUS_SUCCESS;
}

static NTSTATUS aaudio_wow64_get_current_padding(void *args)
{
    struct
    {
        stream_handle stream;
        HRESULT result;
        PTR32 padding;
    } *params32 = args;
    struct get_current_padding_params params =
    {
        .stream = params32->stream,
        .padding = ULongToPtr(params32->padding)
    };
    aaudio_get_current_padding(&params);
    params32->result = params.result;
    return STATUS_SUCCESS;
}

static NTSTATUS aaudio_wow64_get_next_packet_size(void *args)
{
    struct
    {
        stream_handle stream;
        HRESULT result;
        PTR32 frames;
    } *params32 = args;
    struct get_next_packet_size_params params =
    {
        .stream = params32->stream,
        .frames = ULongToPtr(params32->frames)
    };
    aaudio_get_next_packet_size(&params);
    params32->result = params.result;
    return STATUS_SUCCESS;
}

static NTSTATUS aaudio_wow64_get_frequency(void *args)
{
    struct
    {
        stream_handle stream;
        HRESULT result;
        PTR32 freq;
    } *params32 = args;
    struct get_frequency_params params =
    {
        .stream = params32->stream,
        .freq = ULongToPtr(params32->freq)
    };
    aaudio_get_frequency(&params);
    params32->result = params.result;
    return STATUS_SUCCESS;
}

static NTSTATUS aaudio_wow64_get_position(void *args)
{
    struct
    {
        stream_handle stream;
        BOOL device;
        HRESULT result;
        PTR32 pos;
        PTR32 qpctime;
    } *params32 = args;
    struct get_position_params params =
    {
        .stream = params32->stream,
        .device = params32->device,
        .pos = ULongToPtr(params32->pos),
        .qpctime = ULongToPtr(params32->qpctime)
    };
    aaudio_get_position(&params);
    params32->result = params.result;
    return STATUS_SUCCESS;
}

static NTSTATUS aaudio_wow64_set_volumes(void *args)
{
    struct
    {
        stream_handle stream;
        float master_volume;
        PTR32 volumes;
        PTR32 session_volumes;
    } *params32 = args;
    struct set_volumes_params params =
    {
        .stream = params32->stream,
        .master_volume = params32->master_volume,
        .volumes = ULongToPtr(params32->volumes),
        .session_volumes = ULongToPtr(params32->session_volumes),
    };
    return aaudio_set_volumes(&params);
}

static NTSTATUS aaudio_wow64_set_event_handle(void *args)
{
    struct
    {
        stream_handle stream;
        PTR32 event;
        HRESULT result;
    } *params32 = args;
    struct set_event_handle_params params =
    {
        .stream = params32->stream,
        .event = ULongToHandle(params32->event)
    };

    aaudio_set_event_handle(&params);
    params32->result = params.result;
    return STATUS_SUCCESS;
}

static NTSTATUS aaudio_wow64_get_prop_value(void *args)
{
    struct propvariant32
    {
        WORD vt;
        WORD pad1, pad2, pad3;
        union
        {
            ULONG ulVal;
            PTR32 ptr;
            ULARGE_INTEGER uhVal;
        };
    } *value32;
    struct
    {
        PTR32 device;
        EDataFlow flow;
        PTR32 guid;
        PTR32 prop;
        HRESULT result;
        PTR32 value;
        PTR32 buffer; /* caller allocated buffer to hold value's strings */
        PTR32 buffer_size;
    } *params32 = args;
    PROPVARIANT value;
    struct get_prop_value_params params =
    {
        .device = ULongToPtr(params32->device),
        .flow = params32->flow,
        .guid = ULongToPtr(params32->guid),
        .prop = ULongToPtr(params32->prop),
        .value = &value,
        .buffer = ULongToPtr(params32->buffer),
        .buffer_size = ULongToPtr(params32->buffer_size)
    };
    aaudio_get_prop_value(&params);
    params32->result = params.result;
    if (SUCCEEDED(params.result))
    {
        value32 = UlongToPtr(params32->value);
        value32->vt = value.vt;
        switch (value.vt)
        {
        case VT_UI4:
            value32->ulVal = value.ulVal;
            break;
        case VT_LPWSTR:
            value32->ptr = params32->buffer;
            break;
        default:
            FIXME("Unhandled vt %04x\n", value.vt);
        }
    }
    return STATUS_SUCCESS;
}

const unixlib_entry_t __wine_unix_call_wow64_funcs[] =
{
    aaudio_wow64_process_attach,
    aaudio_not_implemented,
    aaudio_not_implemented,
    aaudio_not_implemented,
    aaudio_wow64_get_endpoint_ids,
    aaudio_wow64_create_stream,
    aaudio_wow64_release_stream,
    aaudio_start,
    aaudio_stop,
    aaudio_reset,
    aaudio_wow64_get_render_buffer,
    aaudio_release_render_buffer,
    aaudio_wow64_get_capture_buffer,
    aaudio_release_capture_buffer,
    aaudio_wow64_is_format_supported,
    aaudio_not_implemented,
    aaudio_wow64_get_mix_format,
    aaudio_wow64_get_device_period,
    aaudio_wow64_get_buffer_size,
    aaudio_wow64_get_latency,
    aaudio_wow64_get_current_padding,
    aaudio_wow64_get_next_packet_size,
    aaudio_wow64_get_frequency,
    aaudio_wow64_get_position,
    aaudio_wow64_set_volumes,
    aaudio_wow64_set_event_handle,
    aaudio_not_implemented,
    aaudio_wow64_test_connect,
    aaudio_is_started,
    aaudio_wow64_get_prop_value,
    aaudio_not_implemented,
    aaudio_not_implemented,
    aaudio_not_implemented,
    aaudio_not_implemented,
    aaudio_not_implemented,
    aaudio_not_implemented,
    aaudio_not_implemented,
};

C_ASSERT(ARRAYSIZE(__wine_unix_call_wow64_funcs) == funcs_count);

#endif /* _WIN64 */
