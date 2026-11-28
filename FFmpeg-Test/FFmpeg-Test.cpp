#include "resource.h"
#include "../../ClassFourGradeSevenMessageCollector/ExternAPI-MSGCLT/Logger.h"
#include <windows.h>
#include <mmsystem.h>
#include <cstdio>
#include <process.h>
#include <atomic>
#include <mutex>
#include <deque>
#include <cstring>
#include <cstdint>
#include <string>
#include <new>
extern "C" {
#include <libavformat/avformat.h>
#include <libavformat/avio.h>
#include <libavcodec/avcodec.h>
#include <libswscale/swscale.h>
#include <libavutil/imgutils.h>
#include <libswresample/swresample.h>
#include <libavutil/opt.h>
}
#pragma comment(lib, "winmm.lib")
using namespace std;

bool LOOP_PLAYBACK = true;
int OUT_SAMPLE_RATE = 44100;
const int OUT_CHANNELS = 2;

// ===== 全局状态 =====
struct ResourceStream {
	const uint8_t* data{};
	int64_t size = 0;
	int64_t position = 0;
};

AVFormatContext* g_fmt{};
AVIOContext* g_resourceIo{};
ResourceStream g_resourceStream;
AVCodecContext* g_vCodec{};
AVCodecContext* g_aCodec{};
SwsContext* g_sws{};
SwrContext* g_swr{};
AVFrame* g_vFrame{};
AVFrame* g_rgb{};
uint8_t* g_buf{};
uint8_t* g_pendingBuf{};
int g_rgbStride = 0;
int g_vIdx = -1, g_aIdx = -1;
BITMAPINFO g_bmi = {};
AVPacket* g_readPkt{};
double g_vTimeBase = 0.0, g_aTimeBase = 0.0;

mutex g_vMtx, g_aMtx;
deque<AVPacket*> g_vQueue, g_aQueue;
atomic<bool> g_readerRunning{ false };
atomic<bool> g_playing{ true };
atomic<bool> g_eof{ false };
atomic<double> g_audioClock{ 0.0 };
atomic<double> g_audioBasePts{ -1.0 };
atomic<unsigned long> g_audioBaseSamples{ 0 };
atomic<bool> g_audioClockStarted{ false };
atomic<bool> g_audioDrainSent{ false };
atomic<bool> g_audioDecodeFinished{ false };
atomic<bool> g_audioFinished{ false };
atomic<bool> g_audioOutputFailed{ false };
atomic<bool> g_playbackAtEnd{ false };
atomic<bool> g_restartRequested{ false };
HANDLE g_videoWakeEvent{};
HANDLE g_readerWakeEvent{};
atomic<double> g_audioFinishPts{ 0.0 };
atomic<double> g_audioFinishWall{ 0.0 };
double g_videoPendingPts = 0.0;
double g_videoWallStartPts = 0.0;
double g_videoWallStart = 0.0;
double g_lastDecodedVideoPts = 0.0;
bool g_videoStarted = false;
bool g_videoDrainSent = false;
bool g_pendingVideo = false;
bool g_hasLastDecodedVideoPts = false;
bool g_hasAudio = false;
double g_pauseStartedAt = 0.0;

// 视频渲染线程
HANDLE g_videoThread = 0;
atomic<bool> g_videoRunning{ false };
HWND g_hwnd = 0;

// 统计
atomic<long long> g_framesDecoded{ 0 };
atomic<long long> g_framesDisplayed{ 0 };
double g_statLastTime = 0.0;
long long g_statLastDecoded = 0;
long long g_statLastDisplayed = 0;
double g_lastVideoPtsStat = 0.0;

HWAVEOUT g_hWaveOut{};
const int AUDIO_BUF_COUNT = 4;
const int AUDIO_BUF_SAMPLES = 4096;
struct AudioBuf {
	WAVEHDR hdr;
	short data[AUDIO_BUF_SAMPLES * OUT_CHANNELS];
	atomic<bool> inUse{ false };
};
AudioBuf g_audioBufs[AUDIO_BUF_COUNT];
int g_nextAudioBuf = 0;
atomic<bool> g_audioRunning{ false };

double NowSec() {
	LARGE_INTEGER f, c;
	QueryPerformanceFrequency(&f);
	QueryPerformanceCounter(&c);
	return (double)c.QuadPart / f.QuadPart;
}

// Sleep close to the deadline without spending a full core on a final spin.
void PreciseWaitUntil(double targetSec, double maxSliceSec = 0.05) {
	while (g_videoRunning && g_playing) {
		double remain = targetSec - NowSec();
		if (remain <= 0.0) return;

		if (remain > 0.002) {
			double sleepSec = remain - 0.001;
			if (sleepSec > maxSliceSec) sleepSec = maxSliceSec;
			DWORD sleepMs = (DWORD)(sleepSec * 1000.0);
			if (sleepMs > 0) Sleep(sleepMs);
			continue;
		}

		Sleep(1);
	}
}

double GetMasterClock() {
	if (g_hasAudio && !g_audioOutputFailed) {
		if (g_audioBasePts.load() >= 0.0) {
			if (g_audioFinished.load()) {
				double elapsed = g_playing ? NowSec() - g_audioFinishWall.load() : 0.0;
				return g_audioFinishPts.load() + elapsed;
			}
			return g_audioClock.load();
		}
		return -1e30;
	}
	return g_videoWallStartPts + (NowSec() - g_videoWallStart);
}

int ReadResource(void* opaque, uint8_t* buffer, int bufferSize) {
	auto* stream = static_cast<ResourceStream*>(opaque);
	if (!stream || !buffer || bufferSize <= 0) return AVERROR(EINVAL);
	if (stream->position >= stream->size) return AVERROR_EOF;
	int64_t remaining = stream->size - stream->position;
	int bytesToRead = (int)(remaining < bufferSize ? remaining : bufferSize);
	memcpy(buffer, stream->data + stream->position, (size_t)bytesToRead);
	stream->position += bytesToRead;
	return bytesToRead;
}

int64_t SeekResource(void* opaque, int64_t offset, int whence) {
	auto* stream = static_cast<ResourceStream*>(opaque);
	if (!stream) return AVERROR(EINVAL);
	if ((whence & ~AVSEEK_FORCE) == AVSEEK_SIZE) return stream->size;
	int origin = whence & ~AVSEEK_FORCE;
	int64_t base = 0;
	if (origin == SEEK_SET) base = 0;
	else if (origin == SEEK_CUR) base = stream->position;
	else if (origin == SEEK_END) base = stream->size;
	else return AVERROR(EINVAL);
	if (offset < -base || offset > stream->size - base) return AVERROR(EINVAL);
	stream->position = base + offset;
	return stream->position;
}

void CloseVideoInput() {
	if (g_fmt) avformat_close_input(&g_fmt);
	if (g_resourceIo) avio_context_free(&g_resourceIo);
	g_resourceStream = {};
	if (g_vFrame) av_frame_free(&g_vFrame);
	if (g_rgb) av_frame_free(&g_rgb);
	if (g_sws) sws_freeContext(g_sws);
	g_sws = 0;
	if (g_vCodec) avcodec_free_context(&g_vCodec);
	delete[] g_buf;
	g_buf = 0;
	delete[] g_pendingBuf;
	g_pendingBuf = 0;
	g_vIdx = -1;
	g_vTimeBase = 0.0;
}

void LogAvError(const char* operation, int error) {
	char errorText[AV_ERROR_MAX_STRING_SIZE]{};
	av_strerror(error, errorText, sizeof(errorText));
	LOGGER.error("%s failed: %s (%d)", operation, errorText, error);
}
std::string W2S(const std::wstring& wstr) {
	if (wstr.empty()) return {};
	int n = WideCharToMultiByte(CP_UTF8, 0, wstr.data(), (int)wstr.size(),
		nullptr, 0, nullptr, nullptr);
	if (n <= 0) return {};
	std::string out(n, 0);
	WideCharToMultiByte(CP_UTF8, 0, wstr.data(), (int)wstr.size(),
		&out[0], n, nullptr, nullptr);
	return out;
}
bool InitVideo(const wchar_t* source, bool isResource = false) {
	if (!source) {
		LOGGER.error("video input source is null");
		return false;
	}

	int ret = 0;
	if (isResource) {
		LOGGER.info("opening executable RCDATA resource");
		HMODULE module = GetModuleHandleW(0);
		HRSRC resource = FindResourceW(module, source, RT_RCDATA);
		if (!resource) {
			LOGGER.error("FindResourceW failed for RCDATA (win32=%lu)", GetLastError());
			return false;
		}

		DWORD resourceSize = SizeofResource(module, resource);
		HGLOBAL loadedResource = LoadResource(module, resource);
		const void* resourceData = loadedResource ? LockResource(loadedResource) : 0;
		if (!resourceData || resourceSize == 0) {
			LOGGER.error("RCDATA is empty or unavailable (size=%lu, win32=%lu)", resourceSize, GetLastError());
			return false;
		}
		LOGGER.info("RCDATA loaded in-place: %lu bytes", resourceSize);

		g_resourceStream.data = static_cast<const uint8_t*>(resourceData);
		g_resourceStream.size = resourceSize;
		constexpr int ioBufferSize = 32 * 1024;
		unsigned char* ioBuffer = (unsigned char*)av_malloc(ioBufferSize);
		if (!ioBuffer) {
			LOGGER.error("av_malloc(%d) failed for resource I/O", ioBufferSize);
			return false;
		}
		g_resourceIo = avio_alloc_context(ioBuffer, ioBufferSize, 0, &g_resourceStream,
			ReadResource, 0, SeekResource);
		if (!g_resourceIo) {
			av_free(ioBuffer);
			LOGGER.error("avio_alloc_context failed for resource input");
			return false;
		}

		g_fmt = avformat_alloc_context();
		if (!g_fmt) {
			LOGGER.error("avformat_alloc_context failed");
			CloseVideoInput();
			return false;
		}
		g_fmt->pb = g_resourceIo;
		g_fmt->flags |= AVFMT_FLAG_CUSTOM_IO;
		ret = avformat_open_input(&g_fmt, 0, 0, 0);
	}
	else {
		int pathSize = WideCharToMultiByte(CP_UTF8, WC_ERR_INVALID_CHARS, source, -1, 0, 0, 0, 0);
		if (pathSize <= 0) {
			LOGGER.error("invalid Unicode video path (win32=%lu)", GetLastError());
			return false;
		}
		LOGGER.debug("video path source=%s", source);
		std::wstring path = source;
		std::string pathUtf8 = W2S(path);
		LOGGER.info("opening video file: %s", pathUtf8.c_str());
		ret = avformat_open_input(&g_fmt, pathUtf8.c_str(), 0, 0);
	}
	if (ret < 0) {
		LogAvError("avformat_open_input", ret);
		CloseVideoInput();
		return false;
	}

	ret = avformat_find_stream_info(g_fmt, 0);
	if (ret < 0) {
		LogAvError("avformat_find_stream_info", ret);
		CloseVideoInput();
		return false;
	}
	LOGGER.info("container=%s, duration=%.3fs, bitrate=%lld, streams=%u",
		g_fmt->iformat ? g_fmt->iformat->name : "unknown",
		g_fmt->duration == AV_NOPTS_VALUE ? 0.0 : (double)g_fmt->duration / AV_TIME_BASE,
		(long long)g_fmt->bit_rate, g_fmt->nb_streams);
	g_vIdx = av_find_best_stream(g_fmt, AVMEDIA_TYPE_VIDEO, -1, -1, 0, 0);
	if (g_vIdx < 0) {
		LogAvError("av_find_best_stream(video)", g_vIdx);
		CloseVideoInput();
		return false;
	}
	AVCodecParameters* par = g_fmt->streams[g_vIdx]->codecpar;
	const AVCodec* dec = avcodec_find_decoder(par->codec_id);
	if (!dec) {
		LOGGER.error("no decoder found for video codec id=%d", par->codec_id);
		CloseVideoInput();
		return false;
	}
	g_vCodec = avcodec_alloc_context3(dec);
	if (!g_vCodec) {
		LOGGER.error("avcodec_alloc_context3 failed for video");
		CloseVideoInput();
		return false;
	}
	ret = avcodec_parameters_to_context(g_vCodec, par);
	if (ret < 0) {
		LogAvError("avcodec_parameters_to_context(video)", ret);
		CloseVideoInput();
		return false;
	}
	ret = avcodec_open2(g_vCodec, dec, 0);
	if (ret < 0) {
		LogAvError("avcodec_open2(video)", ret);
		CloseVideoInput();
		return false;
	}
	AVStream* videoStream = g_fmt->streams[g_vIdx];
	g_vTimeBase = av_q2d(videoStream->time_base);
	AVRational frameRate = videoStream->avg_frame_rate;
	if (frameRate.num <= 0 || frameRate.den <= 0) frameRate = videoStream->r_frame_rate;
	LOGGER.info("video stream=%d codec=%s size=%dx%d pixelFormat=%s timebase=%d/%d fps=%d/%d (%.3f)",
		g_vIdx, dec->name, g_vCodec->width, g_vCodec->height,
		av_get_pix_fmt_name(g_vCodec->pix_fmt), videoStream->time_base.num, videoStream->time_base.den,
		frameRate.num, frameRate.den, frameRate.num > 0 ? av_q2d(frameRate) : 0.0);

	g_sws = sws_getContext(g_vCodec->width, g_vCodec->height, g_vCodec->pix_fmt,
		g_vCodec->width, g_vCodec->height, AV_PIX_FMT_BGR24, SWS_BILINEAR, 0, 0, 0);
	if (!g_sws) {
		LOGGER.error("sws_getContext failed (%dx%d, pixelFormat=%s)", g_vCodec->width,
			g_vCodec->height, av_get_pix_fmt_name(g_vCodec->pix_fmt));
		CloseVideoInput();
		return false;
	}
	g_rgbStride = (g_vCodec->width * 3 + 3) & ~3;
	try {
		g_buf = new uint8_t[(size_t)g_rgbStride * g_vCodec->height];
		g_pendingBuf = new uint8_t[(size_t)g_rgbStride * g_vCodec->height];
	}
	catch (const std::bad_alloc&) {
		LOGGER.error("failed allocating video frame buffers (%d x %d)", g_rgbStride, g_vCodec->height);
		CloseVideoInput();
		return false;
	}
	memset(g_buf, 0, (size_t)g_rgbStride * g_vCodec->height);
	memset(g_pendingBuf, 0, (size_t)g_rgbStride * g_vCodec->height);
	g_vFrame = av_frame_alloc();
	g_rgb = av_frame_alloc();
	if (!g_vFrame || !g_rgb) {
		LOGGER.error("av_frame_alloc failed for video frames");
		CloseVideoInput();
		return false;
	}
	ret = av_image_fill_arrays(g_rgb->data, g_rgb->linesize, g_pendingBuf,
		AV_PIX_FMT_BGR24, g_vCodec->width, g_vCodec->height, 1);
	if (ret < 0) {
		LogAvError("av_image_fill_arrays", ret);
		CloseVideoInput();
		return false;
	}
	g_rgb->linesize[0] = g_rgbStride;

	g_bmi.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
	g_bmi.bmiHeader.biWidth = g_vCodec->width;
	g_bmi.bmiHeader.biHeight = -g_vCodec->height;
	g_bmi.bmiHeader.biPlanes = 1;
	g_bmi.bmiHeader.biBitCount = 24;
	g_bmi.bmiHeader.biCompression = BI_RGB;
	LOGGER.info("video input ready: duration=%.3fs, first video frame buffers=%zu bytes each",
		g_fmt->duration == AV_NOPTS_VALUE ? 0.0 : (double)g_fmt->duration / AV_TIME_BASE,
		(size_t)g_rgbStride * g_vCodec->height);
	return true;
}

bool InitAudio() {
	g_aIdx = av_find_best_stream(g_fmt, AVMEDIA_TYPE_AUDIO, -1, -1, 0, 0);
	if (g_aIdx < 0) {
		LOGGER.warn("no audio stream found (%d); continuing video-only", g_aIdx);
		return false;
	}

	AVCodecParameters* par = g_fmt->streams[g_aIdx]->codecpar;
	const AVCodec* dec = avcodec_find_decoder(par->codec_id);
	if (!dec) {
		LOGGER.error("no decoder found for audio codec id=%d", par->codec_id);
		return false;
	}
	g_aCodec = avcodec_alloc_context3(dec);
	if (!g_aCodec) {
		LOGGER.error("avcodec_alloc_context3 failed for audio");
		return false;
	}
	int ret = avcodec_parameters_to_context(g_aCodec, par);
	if (ret < 0) { LogAvError("avcodec_parameters_to_context(audio)", ret); return false; }
	ret = avcodec_open2(g_aCodec, dec, 0);
	if (ret < 0) { LogAvError("avcodec_open2(audio)", ret); return false; }
	LOGGER.info("audio stream=%d codec=%s channels=%d rate=%d format=%s timebase=%d/%d",
		g_aIdx, dec->name, g_aCodec->ch_layout.nb_channels, g_aCodec->sample_rate,
		av_get_sample_fmt_name(g_aCodec->sample_fmt),
		g_fmt->streams[g_aIdx]->time_base.num, g_fmt->streams[g_aIdx]->time_base.den);
	g_aTimeBase = av_q2d(g_fmt->streams[g_aIdx]->time_base);
	LOGGER.info("codec=%s, rate=%d, fmt=%d, timebase=%.6f",
		dec->name, g_aCodec->sample_rate, g_aCodec->sample_fmt, g_aTimeBase);

	AVChannelLayout outLayout;
	av_channel_layout_default(&outLayout, OUT_CHANNELS);
	ret = swr_alloc_set_opts2(&g_swr,
		&outLayout, AV_SAMPLE_FMT_S16, OUT_SAMPLE_RATE,
		&g_aCodec->ch_layout, g_aCodec->sample_fmt, g_aCodec->sample_rate, 0, 0);
	if (ret < 0) { LogAvError("swr_alloc_set_opts2", ret); return false; }
	ret = swr_init(g_swr);
	if (ret < 0) { LogAvError("swr_init", ret); return false; }
	LOGGER.info("audio output: PCM S16, %d Hz, %d channels", OUT_SAMPLE_RATE, OUT_CHANNELS);

	WAVEFORMATEX wfx = {};
	wfx.wFormatTag = WAVE_FORMAT_PCM;
	wfx.nChannels = OUT_CHANNELS;
	wfx.nSamplesPerSec = OUT_SAMPLE_RATE;
	wfx.wBitsPerSample = 16;
	wfx.nBlockAlign = wfx.nChannels * wfx.wBitsPerSample / 8;
	wfx.nAvgBytesPerSec = wfx.nSamplesPerSec * wfx.nBlockAlign;
	MMRESULT mmr = waveOutOpen(&g_hWaveOut, WAVE_MAPPER, &wfx, 0, 0, CALLBACK_NULL);
	if (mmr != MMSYSERR_NOERROR) {
		LOGGER.error("waveOutOpen failed mmr=%u", mmr);
		return false;
	}
	for (int i = 0; i < AUDIO_BUF_COUNT; i++) {
		memset(&g_audioBufs[i].hdr, 0, sizeof(WAVEHDR));
		g_audioBufs[i].hdr.lpData = (LPSTR)g_audioBufs[i].data;
		g_audioBufs[i].hdr.dwBufferLength = 0;
		g_audioBufs[i].inUse = false;
	}
	LOGGER.info("waveOut opened ok, %d bufs x %d samples", AUDIO_BUF_COUNT, AUDIO_BUF_SAMPLES);
	return true;
}

unsigned __stdcall ReaderThread(void*) {
	LOGGER.SetName("Reader thread");
	g_readPkt = av_packet_alloc();
	while (g_readerRunning) {
		if (g_eof) {
			if (g_readerWakeEvent) WaitForSingleObject(g_readerWakeEvent, INFINITE);
			else Sleep(50);
			continue;
		}
		int r = av_read_frame(g_fmt, g_readPkt);
		if (r < 0) {
			LOGGER.info("EOF reached, pushing drain markers");
			g_vMtx.lock(); g_vQueue.push_back(0); g_vMtx.unlock();
			if (g_hasAudio) { g_aMtx.lock(); g_aQueue.push_back(0); g_aMtx.unlock(); }
			g_eof = true;
			continue;
		}
		AVPacket* pkt = av_packet_alloc();
		av_packet_move_ref(pkt, g_readPkt);
		if (pkt->stream_index == g_vIdx) {
			g_vMtx.lock(); g_vQueue.push_back(pkt); g_vMtx.unlock();
		}
		else if (g_hasAudio && pkt->stream_index == g_aIdx) {
			g_aMtx.lock(); g_aQueue.push_back(pkt); g_aMtx.unlock();
		}
		else {
			av_packet_free(&pkt);
		}
	}
	av_packet_free(&g_readPkt);
	return 0;
}

bool DecodeVideoNext() {
	while (true) {
		int ret = avcodec_receive_frame(g_vCodec, g_vFrame);
		if (ret == 0) {
			sws_scale(g_sws, g_vFrame->data, g_vFrame->linesize, 0,
				g_vCodec->height, g_rgb->data, g_rgb->linesize);
			AVStream* stream = g_fmt->streams[g_vIdx];
			int64_t timestamp = g_vFrame->best_effort_timestamp;
			if (timestamp == AV_NOPTS_VALUE) timestamp = g_vFrame->pts;
			double frameDuration = g_vFrame->duration > 0 ? g_vFrame->duration * g_vTimeBase : 0.0;
			if (frameDuration <= 0.0) {
				AVRational fr = stream->avg_frame_rate;
				if (fr.num <= 0 || fr.den <= 0) fr = stream->r_frame_rate;
				frameDuration = fr.num > 0 && fr.den > 0 ? av_q2d(av_inv_q(fr)) : 1.0 / 30.0;
			}
			if (timestamp != AV_NOPTS_VALUE) g_videoPendingPts = timestamp * g_vTimeBase;
			else if (g_hasLastDecodedVideoPts) g_videoPendingPts = g_lastDecodedVideoPts + frameDuration;
			else g_videoPendingPts = stream->start_time != AV_NOPTS_VALUE ? stream->start_time * g_vTimeBase : 0.0;
			g_lastDecodedVideoPts = g_videoPendingPts;
			g_hasLastDecodedVideoPts = true;
			if (!g_videoStarted) {
				g_videoStarted = true;
				g_videoWallStartPts = g_videoPendingPts;
				g_videoWallStart = NowSec();
				LOGGER.info("first frame pts=%.3f, wallStart=%.3f", g_videoPendingPts, g_videoWallStart);
			}
			g_framesDecoded++;
			return true;
		}
		if (ret == AVERROR(EAGAIN)) {
			AVPacket* pkt{};
			bool hasPacket = false;
			{
				lock_guard<mutex> lock(g_vMtx);
				if (!g_vQueue.empty()) { pkt = g_vQueue.front(); g_vQueue.pop_front(); hasPacket = true; }
			}
			if (!hasPacket) return false;
			if (!pkt) {
				if (!g_videoDrainSent) {
					g_videoDrainSent = true;
					LOGGER.info("sending video drain");
					avcodec_send_packet(g_vCodec, 0);
				}
				continue;
			}
			avcodec_send_packet(g_vCodec, pkt);
			av_packet_free(&pkt);
		}
		else {
			if (ret != AVERROR_EOF) LOGGER.warn("receive_frame ret=%d", ret);
			return false;
		}
	}
}

int FillAudioBuffer(short* out, int maxSamples) {
	if (g_audioDecodeFinished) return 0;
	int totalOut = 0;
	while (totalOut < maxSamples && g_audioRunning) {
		AVFrame* aFrame = av_frame_alloc();
		if (!aFrame) return totalOut;
		int ret = avcodec_receive_frame(g_aCodec, aFrame);
		if (ret == 0) {
			if (g_audioBasePts.load() < 0.0) {
				int64_t timestamp = aFrame->best_effort_timestamp;
				if (timestamp == AV_NOPTS_VALUE) timestamp = aFrame->pts;
				if (timestamp == AV_NOPTS_VALUE) {
					AVStream* stream = g_fmt->streams[g_aIdx];
					timestamp = stream->start_time != AV_NOPTS_VALUE ? stream->start_time : 0;
				}
				g_audioBasePts = timestamp * g_aTimeBase;
				LOGGER.info("audio base pts=%.3f", g_audioBasePts.load());
			}
			uint8_t* outData[1] = { (uint8_t*)out + totalOut * OUT_CHANNELS * sizeof(short) };
			int outSamples = swr_convert(g_swr, outData, maxSamples - totalOut,
				(const uint8_t**)aFrame->data, aFrame->nb_samples);
			if (outSamples > 0) totalOut += outSamples;
			av_frame_free(&aFrame);
		}
		else if (ret == AVERROR(EAGAIN)) {
			av_frame_free(&aFrame);
			AVPacket* pkt{};
			bool hasPacket = false;
			{
				lock_guard<mutex> lock(g_aMtx);
				if (!g_aQueue.empty()) { pkt = g_aQueue.front(); g_aQueue.pop_front(); hasPacket = true; }
			}
			if (!hasPacket) break;
			if (!pkt) {
				if (!g_audioDrainSent) {
					g_audioDrainSent = true;
					LOGGER.info("sending audio drain");
					avcodec_send_packet(g_aCodec, 0);
				}
				continue;
			}
			avcodec_send_packet(g_aCodec, pkt);
			av_packet_free(&pkt);
		}
		else {
			av_frame_free(&aFrame);
			if (ret == AVERROR_EOF) {
				uint8_t* outData[1] = { (uint8_t*)out + totalOut * OUT_CHANNELS * sizeof(short) };
				int outSamples = swr_convert(g_swr, outData, maxSamples - totalOut, 0, 0);
				if (outSamples > 0) totalOut += outSamples;
				else {
					if (!g_audioDecodeFinished.exchange(true))
						LOGGER.info("audio decode finished");
					break;
				}
			}
			else {
				LOGGER.warn("receive_frame ret=%d", ret);
				break;
			}
		}
	}
	return totalOut;
}

void UpdateAudioClock() {
	if (!g_hWaveOut || !g_audioClockStarted || g_audioBasePts.load() < 0.0) return;
	MMTIME position = {};
	position.wType = TIME_SAMPLES;
	if (waveOutGetPosition(g_hWaveOut, &position, sizeof(position)) == MMSYSERR_NOERROR) {
		unsigned long playedSamples = position.u.sample - g_audioBaseSamples.load();
		g_audioClock = g_audioBasePts.load() + (double)playedSamples / OUT_SAMPLE_RATE;
	}
}

unsigned __stdcall AudioThread(void*) {
	LOGGER.SetName("Audio thread");
	while (g_audioRunning) {
		UpdateAudioClock();
		for (int i = 0; i < AUDIO_BUF_COUNT; i++) {
			if (g_audioBufs[i].inUse && (g_audioBufs[i].hdr.dwFlags & WHDR_DONE)) {
				waveOutUnprepareHeader(g_hWaveOut, &g_audioBufs[i].hdr, sizeof(WAVEHDR));
				g_audioBufs[i].inUse = false;
			}
		}
		if (!g_playing) { Sleep(20); continue; }
		AudioBuf* buf{};
		for (int i = 0; i < AUDIO_BUF_COUNT; i++) {
			int idx = (g_nextAudioBuf + i) % AUDIO_BUF_COUNT;
			if (!g_audioBufs[idx].inUse) { buf = &g_audioBufs[idx]; g_nextAudioBuf = idx; break; }
		}
		if (!buf) { Sleep(10); continue; }
		int samples = FillAudioBuffer(buf->data, AUDIO_BUF_SAMPLES);
		if (samples <= 0) {
			if (g_audioDecodeFinished) {
				bool buffersInUse = false;
				for (int i = 0; i < AUDIO_BUF_COUNT; i++) buffersInUse = buffersInUse || g_audioBufs[i].inUse;
				if (!buffersInUse && !g_audioFinished.exchange(true)) {
					UpdateAudioClock();
					g_audioFinishPts = g_audioClock.load();
					g_audioFinishWall = NowSec();
					LOGGER.info("audio finished, finishPts=%.3f", g_audioFinishPts.load());
				}
			}
			Sleep(10);
			continue;
		}
		buf->hdr.dwBufferLength = samples * OUT_CHANNELS * sizeof(short);
		if (waveOutPrepareHeader(g_hWaveOut, &buf->hdr, sizeof(WAVEHDR)) != MMSYSERR_NOERROR) {
			LOGGER.error("waveOutPrepareHeader failed");
			g_audioOutputFailed = true;
			g_audioRunning = false;
			break;
		}
		if (!g_audioClockStarted) {
			MMTIME position = {};
			position.wType = TIME_SAMPLES;
			if (waveOutGetPosition(g_hWaveOut, &position, sizeof(position)) == MMSYSERR_NOERROR)
				g_audioBaseSamples = position.u.sample;
			g_audioClockStarted = true;
		}
		buf->inUse = true;
		if (waveOutWrite(g_hWaveOut, &buf->hdr, sizeof(WAVEHDR)) != MMSYSERR_NOERROR) {
			LOGGER.error("waveOutWrite failed");
			waveOutUnprepareHeader(g_hWaveOut, &buf->hdr, sizeof(WAVEHDR));
			buf->inUse = false;
			g_audioOutputFailed = true;
			g_audioRunning = false;
			break;
		}
	}
	return 0;
}

void ResetAll() {
	LOGGER.info("resetting playback");
	{
		lock_guard<mutex> lock(g_vMtx);
		for (auto* p : g_vQueue) if (p) av_packet_free(&p);
		g_vQueue.clear();
	}
	{
		lock_guard<mutex> lock(g_aMtx);
		for (auto* p : g_aQueue) if (p) av_packet_free(&p);
		g_aQueue.clear();
	}
	if (g_hWaveOut) waveOutReset(g_hWaveOut);
	av_seek_frame(g_fmt, g_vIdx, 0, AVSEEK_FLAG_BACKWARD);
	avcodec_flush_buffers(g_vCodec);
	if (g_hasAudio) {
		av_seek_frame(g_fmt, g_aIdx, 0, AVSEEK_FLAG_BACKWARD);
		avcodec_flush_buffers(g_aCodec);
		swr_close(g_swr);
		swr_init(g_swr);
	}
	g_eof = false;
	g_audioBasePts = -1.0;
	g_audioClock = 0.0;
	g_audioBaseSamples = 0;
	g_audioClockStarted = false;
	g_audioDrainSent = false;
	g_audioDecodeFinished = false;
	g_audioFinished = false;
	g_playbackAtEnd = false;
	g_audioFinishPts = 0.0;
	g_audioFinishWall = 0.0;
	g_videoPendingPts = 0.0;
	if (g_readerWakeEvent) SetEvent(g_readerWakeEvent);
	g_videoStarted = false;
	g_videoDrainSent = false;
	g_pendingVideo = false;
	g_hasLastDecodedVideoPts = false;
	g_pauseStartedAt = 0.0;
	g_statLastTime = NowSec();
	g_statLastDecoded = g_framesDecoded.load();
	g_statLastDisplayed = g_framesDisplayed.load();
}

// ===== 视频渲染线程：取代 WM_TIMER =====
unsigned __stdcall VideoThread(void*) {
	LOGGER.SetName("Render thread");
	g_statLastTime = NowSec();
	g_statLastDecoded = 0;
	g_statLastDisplayed = 0;
	g_lastVideoPtsStat = 0.0;

	while (g_videoRunning) {
		if (g_restartRequested.exchange(false)) {
			LOGGER.info("restarting playback from beginning");
			ResetAll();
			g_playbackAtEnd = false;
			g_playing = true;
		}
		if (!g_playing) {
			if (g_videoWakeEvent) WaitForSingleObject(g_videoWakeEvent, INFINITE);
			else Sleep(50);
			continue;
		}

		// 若没有待显示帧，尝试解码一帧
		if (!g_pendingVideo) {
			if (DecodeVideoNext()) {
				g_pendingVideo = true;
			}
			else if (g_eof && (!g_hasAudio || g_audioFinished || g_audioOutputFailed)) {
				LOGGER.info("reached end of stream");
				if (LOOP_PLAYBACK) {
					ResetAll();
				}
				else {
					g_playbackAtEnd = true;
					g_playing = false;
					LOGGER.info("playback stopped at end; press Space to replay");
					continue;
				}
			}
			else {
				Sleep(g_eof ? 10 : 5);
				continue;
			}
		}

		// 根据主时钟决定何时显示
		if (g_pendingVideo) {
			double master = GetMasterClock();
			double targetPts = g_videoPendingPts;
			// 等待直到主时钟到达目标 PTS（最多等待 50ms 一片，避免阻塞退出）
			if (master < targetPts) {
				double waitSec = targetPts - master;
				if (waitSec > 0.05) waitSec = 0.05;
				PreciseWaitUntil(NowSec() + waitSec, 0.005);
				if (!g_videoRunning) break;
				continue; // 重新检查
			}
			// 到达时间，提交帧
			memcpy(g_buf, g_pendingBuf, (size_t)g_rgbStride * g_vCodec->height);
			g_pendingVideo = false;
			g_framesDisplayed++;
			InvalidateRect(g_hwnd, 0, false);
		}

		// 每秒输出统计
		double now = NowSec();
		if (now - g_statLastTime >= 1.0) {
			long long dec = g_framesDecoded.load();
			long long disp = g_framesDisplayed.load();
			long long decDelta = dec - g_statLastDecoded;
			long long dispDelta = disp - g_statLastDisplayed;
			double elapsed = now - g_statLastTime;
			double decFps = decDelta / elapsed;
			double dispFps = dispDelta / elapsed;
			size_t vq = 0, aq = 0;
			{ lock_guard<mutex> lock(g_vMtx); vq = g_vQueue.size(); }
			{ lock_guard<mutex> lock(g_aMtx); aq = g_aQueue.size(); }
			int audioInUse = 0;
			for (int i = 0; i < AUDIO_BUF_COUNT; i++) if (g_audioBufs[i].inUse) audioInUse++;

			LOGGER.debug("decoded=%.1ffps displayed=%.1ffps master=%.3f vPts=%.3f aClock=%.3f aBase=%.3f "
						 "vQueue=%zu aQueue=%zu audioBuf=%d/%d eof=%d aFinished=%d pending=%d",
						 decFps, dispFps, GetMasterClock(), g_videoPendingPts,
						 g_audioClock.load(), g_audioBasePts.load(),
						 vq, aq, audioInUse, AUDIO_BUF_COUNT,
						 g_eof.load() ? 1 : 0, g_audioFinished.load() ? 1 : 0, g_pendingVideo ? 1 : 0);

			g_statLastTime = now;
			g_statLastDecoded = dec;
			g_statLastDisplayed = disp;
			g_lastVideoPtsStat = g_videoPendingPts;
		}
		Sleep(2);
	}
	return 0;
}

void GetAspectFitRect(RECT client, int vidW, int vidH, RECT* dst) {
	int cw = client.right - client.left, ch = client.bottom - client.top;
	if (cw <= 0 || ch <= 0) { *dst = client; return; }
	double vr = (double)vidW / vidH, wr = (double)cw / ch;
	int w, h;
	if (wr > vr) { h = ch; w = (int)(h * vr + 0.5); }
	else { w = cw; h = (int)(w / vr + 0.5); }
	dst->left = (cw - w) / 2; dst->top = (ch - h) / 2;
	dst->right = dst->left + w; dst->bottom = dst->top + h;
}

LRESULT CALLBACK WndProc(HWND hwnd, UINT msg, WPARAM wparam, LPARAM lparam) {
	switch (msg) {
	case WM_PAINT: {
		PAINTSTRUCT ps;
		HDC dc = BeginPaint(hwnd, &ps);
		RECT rc; GetClientRect(hwnd, &rc);
		HDC memDC = CreateCompatibleDC(dc);
		HBITMAP memBmp = CreateCompatibleBitmap(dc, rc.right, rc.bottom);
		HBITMAP oldBmp = (HBITMAP)SelectObject(memDC, memBmp);
		FillRect(memDC, &rc, (HBRUSH)GetStockObject(BLACK_BRUSH));
		if (g_buf && g_vCodec) {
			RECT dst; GetAspectFitRect(rc, g_vCodec->width, g_vCodec->height, &dst);
			SetStretchBltMode(memDC, HALFTONE);
			SetBrushOrgEx(memDC, 0, 0, 0);
			StretchDIBits(memDC, dst.left, dst.top, dst.right - dst.left, dst.bottom - dst.top,
				0, 0, g_vCodec->width, g_vCodec->height, g_buf, &g_bmi, DIB_RGB_COLORS, SRCCOPY);
		}
		BitBlt(dc, 0, 0, rc.right, rc.bottom, memDC, 0, 0, SRCCOPY);
		SelectObject(memDC, oldBmp);
		DeleteObject(memBmp);
		DeleteDC(memDC);
		EndPaint(hwnd, &ps);
		return 0;
	}
	case WM_SIZE: {
		InvalidateRect(hwnd, 0, false);
		return 0;
	}
	case WM_KEYDOWN: {
		if (wparam == VK_SPACE && (lparam & (1LL << 30)) == 0) {
			if (g_playing.exchange(false)) {
				g_pauseStartedAt = NowSec();
				if (g_hWaveOut) waveOutPause(g_hWaveOut);
				LOGGER.info("paused");
			}
			else if (g_playbackAtEnd) {
				g_restartRequested = true;
				if (g_videoWakeEvent) SetEvent(g_videoWakeEvent);
				LOGGER.info("replay requested");
			}
			else {
				double pauseDuration = NowSec() - g_pauseStartedAt;
				g_videoWallStart += pauseDuration;
				if (g_audioFinished) g_audioFinishWall = g_audioFinishWall.load() + pauseDuration;
				if (g_hWaveOut) waveOutRestart(g_hWaveOut);
				g_playing = true;
				if (g_videoWakeEvent) SetEvent(g_videoWakeEvent);
				LOGGER.info("resumed, paused %.3fs", pauseDuration);
			}
		}
		return 0;
	}
	case WM_DESTROY: {
		PostQuitMessage(0);
		return 0;
	}
	}
	return DefWindowProcW(hwnd, msg, wparam, lparam);
}
static void WStrCopy(WCHAR* dst, const WCHAR* src, SIZE_T maxLen) {
	SIZE_T i = 0;
	if (!maxLen)
		return;
	while (i + 1 < maxLen && src[i]) {
		dst[i] = src[i];
		i++;
	}
	dst[i] = 0;
}
static int WStrCmpI(const WCHAR* a, const WCHAR* b) {
	while (*a && *b) {
		WCHAR ca = *a, cb = *b;
		if (ca >= L'A' && ca <= L'Z')
			ca += 32;
		if (cb >= L'A' && cb <= L'Z')
			cb += 32;
		if (ca != cb)
			return (int)ca - (int)cb;
		a++; b++;
	}
	return (int)*a - (int)*b;
}
static void GetStringValueFromResource(UINT stringID, WCHAR* out, int outChars) {
	out[0] = 0;
	UINT blockID = (stringID >> 4) + 1;
	UINT index = stringID & 0x0F;
	HRSRC hResource = FindResourceW(GetModuleHandleW(0), MAKEINTRESOURCEW(blockID), RT_STRING);
	if (!hResource) return;
	HGLOBAL hGlobal = LoadResource(GetModuleHandleW(0), hResource);
	if (!hGlobal) return;
	const WCHAR* pStringTable = (const WCHAR*)LockResource(hGlobal);
	if (!pStringTable) return;
	const WCHAR* pCurrent = pStringTable;
	for (UINT i = 0; i < index; i++) {
		WORD length = *((const WORD*)pCurrent);
		pCurrent = (const WCHAR*)((const BYTE*)pCurrent + sizeof(WORD) + (length * sizeof(WCHAR)));
	}
	WORD strLength = *((const WORD*)pCurrent);
	pCurrent = (const WCHAR*)((const BYTE*)pCurrent + sizeof(WORD));
	WStrCopy(out, pCurrent, outChars);
	if (strLength < (WORD)outChars) out[strLength] = 0;
}

int wmain(int argc, wchar_t* argv[]) {
	LOGGER.SetName("main");

	wchar_t acceptFile[6];
	GetStringValueFromResource(IDS_ACCEPT_FILE, acceptFile, 5);
	bool bAcceptFile = WStrCmpI(acceptFile, L"true") == 0;
	LOGGER.debug("accept file is %s", bAcceptFile ? "true" : "false");
	const bool isResource = (bAcceptFile ? (argc < 2) : true);
	const wchar_t* input = isResource ? MAKEINTRESOURCEW(IDR_RCDATA1) : argv[1];
	LOGGER.info("input mode: %s", isResource ? "embedded RCDATA" : "file path");
	if (!InitVideo(input, isResource)) {
		LOGGER.error("video initialization failed; see preceding input/FFmpeg diagnostics");
		return -1;
	}
	g_hasAudio = InitAudio();
	if (!g_hasAudio) LOGGER.warn("running without audio");

	MMRESULT timerResult = timeBeginPeriod(1);
	if (timerResult != TIMERR_NOERROR)
		LOGGER.warn("timeBeginPeriod(1) failed: %u; frame timing may be less precise", timerResult);
	else
		LOGGER.info("1ms multimedia timer resolution enabled");

	g_videoWakeEvent = CreateEventW(0, FALSE, FALSE, 0);
	if (!g_videoWakeEvent) LOGGER.warn("video wake event creation failed (win32=%lu); using timed waits", GetLastError());
	g_readerWakeEvent = CreateEventW(0, FALSE, FALSE, 0);
	if (!g_readerWakeEvent) LOGGER.warn("reader wake event creation failed (win32=%lu); using timed waits", GetLastError());

	g_readerRunning = true;
	HANDLE hReader = (HANDLE)_beginthreadex(0, 0, ReaderThread, 0, 0, 0);

	HANDLE hAudio{};
	if (g_hasAudio) {
		g_audioRunning = true;
		hAudio = (HANDLE)_beginthreadex(0, 0, AudioThread, 0, 0, 0);
	}
	WNDCLASSEXW wc{};
	wc.cbSize = sizeof(WNDCLASSEXW);
	wc.lpfnWndProc = WndProc;
	wc.hInstance = GetModuleHandleW(0);
	wc.lpszClassName = L"WindowClass";
	wc.hCursor = LoadCursorW(0, IDC_ARROW);
	RegisterClassExW(&wc);
	RECT rc = { 0, 0, g_vCodec->width, g_vCodec->height };
	DWORD dwStyle = WS_OVERLAPPEDWINDOW;
	AdjustWindowRectEx(&rc, dwStyle, false, 0);

	wchar_t windowTitle[MAX_PATH];
	GetStringValueFromResource(IDS_TITLE, windowTitle, MAX_PATH);
	LOGGER.debug(L"window title: %s", windowTitle);

	wchar_t loopText[6];
	GetStringValueFromResource(IDS_LOOP, loopText, 5);
	LOOP_PLAYBACK = WStrCmpI(loopText, L"true") == 0;
	LOGGER.debug("loop playback setting is %s", LOOP_PLAYBACK ? "true" : "false");

	g_hwnd = CreateWindowExW(0, wc.lpszClassName, windowTitle,
		WS_OVERLAPPEDWINDOW | WS_VISIBLE, CW_USEDEFAULT, CW_USEDEFAULT,
		rc.right - rc.left, rc.bottom - rc.top, 0, 0, wc.hInstance, 0);
	if (!g_hwnd) {
		LOGGER.error("CreateWindowExW failed");
		return -1;
	}

	// 启动视频渲染线程（取代 SetTimer）
	g_videoRunning = true;
	g_videoThread = (HANDLE)_beginthreadex(0, 0, VideoThread, 0, 0, 0);

	MSG msg;
	while (GetMessageW(&msg, 0, 0, 0)) {
		TranslateMessage(&msg);
		DispatchMessageW(&msg);
	}

	LOGGER.info("cleaning up");
	g_videoRunning = false;
	g_readerRunning = false;
	g_audioRunning = false;
	if (g_videoWakeEvent) SetEvent(g_videoWakeEvent);
	if (g_readerWakeEvent) SetEvent(g_readerWakeEvent);
	if (g_videoThread) { WaitForSingleObject(g_videoThread, 2000); CloseHandle(g_videoThread); }
	if (hReader) { WaitForSingleObject(hReader, 2000); CloseHandle(hReader); }
	if (hAudio) { WaitForSingleObject(hAudio, 2000); CloseHandle(hAudio); }
	if (g_hWaveOut) {
		waveOutReset(g_hWaveOut);
		for (int i = 0; i < AUDIO_BUF_COUNT; i++) {
			if (g_audioBufs[i].hdr.dwFlags & WHDR_PREPARED)
				waveOutUnprepareHeader(g_hWaveOut, &g_audioBufs[i].hdr, sizeof(WAVEHDR));
		}
		waveOutClose(g_hWaveOut);
	}
	if (timerResult == TIMERR_NOERROR) timeEndPeriod(1);
	if (g_videoWakeEvent) CloseHandle(g_videoWakeEvent);
	if (g_readerWakeEvent) CloseHandle(g_readerWakeEvent);

	LOGGER.info("playback summary: decoded=%lld displayed=%lld", g_framesDecoded.load(), g_framesDisplayed.load());
	av_packet_free(&g_readPkt);
	if (g_swr) swr_free(&g_swr);
	if (g_aCodec) avcodec_free_context(&g_aCodec);
	CloseVideoInput();
	return 0;
}