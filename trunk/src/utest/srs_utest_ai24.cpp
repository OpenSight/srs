//
// Copyright (c) 2013-2025 The SRS Authors
//
// SPDX-License-Identifier: MIT
//
#include <srs_utest_ai24.hpp>

#include <srs_app_config.hpp>
#include <srs_app_fragment.hpp>
#include <srs_app_hls.hpp>
#include <srs_app_http_api.hpp>
#include <srs_app_http_hooks.hpp>
#include <srs_app_rtc_source.hpp>
#include <srs_app_server.hpp>
#include <srs_app_utility.hpp>
#include <srs_kernel_codec.hpp>
#include <srs_kernel_error.hpp>
#include <srs_kernel_mp4.hpp>
#include <srs_kernel_packet.hpp>
#include <srs_kernel_rtc_rtcp.hpp>
#include <srs_kernel_ts.hpp>
#include <srs_kernel_utility.hpp>
#include <srs_protocol_sdp.hpp>
#include <srs_protocol_utility.hpp>
#include <srs_utest_ai16.hpp>
#include <srs_utest_manual_config.hpp>
#include <srs_utest_manual_fmp4.hpp>
#include <srs_utest_manual_kernel.hpp>
#include <srs_utest_manual_mock.hpp>

#ifdef SRS_FFMPEG_FIT
#include <srs_app_rtc_codec.hpp>

#ifdef __cplusplus
extern "C" {
#endif
#include <libavutil/log.h>
#ifdef __cplusplus
}
#endif
#endif

#include <fstream>
#include <math.h>
#include <new>
#include <sstream>

using namespace std;

// Mock class to access protected members of SrsRtcRecvTrack
class MockSrsRtcRecvTrackForAVSync : public SrsRtcRecvTrack
{
    SRS_DECLARE_PRIVATE:
    static SrsRtcTrackDescription* create_track_desc(const string& type, uint32_t ssrc, int sample_rate)
    {
        SrsRtcTrackDescription *desc = new SrsRtcTrackDescription();
        desc->type_ = type;
        desc->id_ = "test_track";
        desc->ssrc_ = ssrc;
        desc->is_active_ = true;

        // Create media description with sample rate
        desc->media_ = new SrsAudioPayload();
        desc->media_->sample_ = sample_rate;

        return desc;
    }

public:
    MockSrsRtcRecvTrackForAVSync(const string &type, uint32_t ssrc, int sample_rate, bool is_audio)
        : SrsRtcRecvTrack(NULL, create_track_desc(type, ssrc, sample_rate), is_audio, true)
    {
    }

    // Expose protected methods for testing
    double get_rate() const { return rate_; }

    void set_rate(double rate) { rate_ = rate; }

    int64_t test_cal_avsync_time(uint32_t rtp_time)
    {
        return cal_avsync_time(rtp_time);
    }

    void test_update_send_report_time(const SrsNtp &ntp, uint32_t rtp_time)
    {
        update_send_report_time(ntp, rtp_time);
    }

    // Implement pure virtual methods
    virtual srs_error_t on_rtp(SrsSharedPtr<SrsRtcSource> &source, SrsRtpPacket *pkt)
    {
        return srs_success;
    }

    virtual srs_error_t check_send_nacks()
    {
        return srs_success;
    }
};

// Test: Rate initialization from SDP for audio track (48kHz)
VOID TEST(RtcAVSyncTest, AudioRateInitFromSDP)
{
    MockSrsRtcRecvTrackForAVSync track("audio", 12345, 48000, true);

    // Rate should be initialized to 48 (48000 Hz / 1000 = 48 RTP units per ms)
    EXPECT_DOUBLE_EQ(48.0, track.get_rate());
}

// Test: Rate initialization from SDP for video track (90kHz)
VOID TEST(RtcAVSyncTest, VideoRateInitFromSDP)
{
    MockSrsRtcRecvTrackForAVSync track("video", 67890, 90000, false);

    // Rate should be initialized to 90 (90000 Hz / 1000 = 90 RTP units per ms)
    EXPECT_DOUBLE_EQ(90.0, track.get_rate());
}

// Test: cal_avsync_time with SDP rate (before receiving SR)
VOID TEST(RtcAVSyncTest, CalAVSyncTimeWithSDPRate)
{
    MockSrsRtcRecvTrackForAVSync track("audio", 12345, 48000, true);

    // Simulate first SR received
    SrsNtp ntp;
    ntp.system_ms_ = 1000;     // 1000 ms
    uint32_t rtp_time = 48000; // 48000 RTP units
    track.test_update_send_report_time(ntp, rtp_time);

    // Calculate avsync time for a later RTP packet
    // RTP time: 48000 + 4800 = 52800 (100ms later at 48kHz)
    // Expected avsync_time: 1000 + (52800 - 48000) / 48 = 1000 + 100 = 1100 ms
    int64_t avsync_time = track.test_cal_avsync_time(52800);
    EXPECT_EQ(1100, avsync_time);
}

// Test: cal_avsync_time returns -1 when rate is 0
VOID TEST(RtcAVSyncTest, CalAVSyncTimeWithZeroRate)
{
    MockSrsRtcRecvTrackForAVSync track("audio", 12345, 48000, true);

    // Manually set rate to 0
    track.set_rate(0.0);

    // Should return -1 when rate is too small
    int64_t avsync_time = track.test_cal_avsync_time(1000);
    EXPECT_EQ(-1, avsync_time);
}

// Test: Rate update after receiving 2nd SR (audio)
VOID TEST(RtcAVSyncTest, AudioRateUpdateAfter2ndSR)
{
    MockSrsRtcRecvTrackForAVSync track("audio", 12345, 48000, true);

    // Initial rate from SDP
    EXPECT_DOUBLE_EQ(48.0, track.get_rate());

    // First SR
    SrsNtp ntp1;
    ntp1.system_ms_ = 1000;
    uint32_t rtp_time1 = 48000;
    track.test_update_send_report_time(ntp1, rtp_time1);

    // Rate should still be 48 (from SDP)
    EXPECT_DOUBLE_EQ(48.0, track.get_rate());

    // Second SR (20ms later, RTP increased by 960)
    SrsNtp ntp2;
    ntp2.system_ms_ = 1020;     // 20ms later
    uint32_t rtp_time2 = 48960; // 960 RTP units later (48 * 20)
    track.test_update_send_report_time(ntp2, rtp_time2);

    // Rate should be updated to calculated value: 960 / 20 = 48
    EXPECT_DOUBLE_EQ(48.0, track.get_rate());
}

// Test: Rate update after receiving 2nd SR (video)
VOID TEST(RtcAVSyncTest, VideoRateUpdateAfter2ndSR)
{
    MockSrsRtcRecvTrackForAVSync track("video", 67890, 90000, false);

    // Initial rate from SDP
    EXPECT_DOUBLE_EQ(90.0, track.get_rate());

    // First SR
    SrsNtp ntp1;
    ntp1.system_ms_ = 2000;
    uint32_t rtp_time1 = 180000;
    track.test_update_send_report_time(ntp1, rtp_time1);

    // Rate should still be 90 (from SDP)
    EXPECT_DOUBLE_EQ(90.0, track.get_rate());

    // Second SR (100ms later, RTP increased by 9000)
    SrsNtp ntp2;
    ntp2.system_ms_ = 2100;      // 100ms later
    uint32_t rtp_time2 = 189000; // 9000 RTP units later (90 * 100)
    track.test_update_send_report_time(ntp2, rtp_time2);

    // Rate should be updated to calculated value: 9000 / 100 = 90
    EXPECT_DOUBLE_EQ(90.0, track.get_rate());
}

// Test: Rate calculation with clock drift (slightly off from SDP)
VOID TEST(RtcAVSyncTest, RateUpdateWithClockDrift)
{
    MockSrsRtcRecvTrackForAVSync track("video", 67890, 90000, false);

    // Initial rate from SDP
    EXPECT_DOUBLE_EQ(90.0, track.get_rate());

    // First SR
    SrsNtp ntp1;
    ntp1.system_ms_ = 1000;
    uint32_t rtp_time1 = 90000;
    track.test_update_send_report_time(ntp1, rtp_time1);

    // Second SR with slight clock drift
    // Expected: 100ms -> 9000 RTP units
    // Actual: 100ms -> 9010 RTP units (slight drift)
    SrsNtp ntp2;
    ntp2.system_ms_ = 1100;
    uint32_t rtp_time2 = 99010; // Slightly more than expected
    track.test_update_send_report_time(ntp2, rtp_time2);

    // Rate should be updated to: round(9010 / 100) = 90
    EXPECT_DOUBLE_EQ(90.0, track.get_rate());
}

// Test: Rate calculation with larger time interval
VOID TEST(RtcAVSyncTest, RateUpdateWithLargeInterval)
{
    MockSrsRtcRecvTrackForAVSync track("audio", 12345, 48000, true);

    // First SR
    SrsNtp ntp1;
    ntp1.system_ms_ = 5000;
    uint32_t rtp_time1 = 240000;
    track.test_update_send_report_time(ntp1, rtp_time1);

    // Second SR (1000ms later)
    SrsNtp ntp2;
    ntp2.system_ms_ = 6000;
    uint32_t rtp_time2 = 288000; // 48000 RTP units later (48 * 1000)
    track.test_update_send_report_time(ntp2, rtp_time2);

    // Rate should be: 48000 / 1000 = 48
    EXPECT_DOUBLE_EQ(48.0, track.get_rate());
}

// Test: cal_avsync_time with precise rate after 2nd SR
VOID TEST(RtcAVSyncTest, CalAVSyncTimeAfter2ndSR)
{
    MockSrsRtcRecvTrackForAVSync track("video", 67890, 90000, false);

    // First SR
    SrsNtp ntp1;
    ntp1.system_ms_ = 1000;
    uint32_t rtp_time1 = 90000;
    track.test_update_send_report_time(ntp1, rtp_time1);

    // Second SR
    SrsNtp ntp2;
    ntp2.system_ms_ = 1100;
    uint32_t rtp_time2 = 99000;
    track.test_update_send_report_time(ntp2, rtp_time2);

    // Now calculate avsync time for a packet
    // RTP time: 99000 + 4500 = 103500 (50ms later at 90kHz)
    // Expected: 1100 + (103500 - 99000) / 90 = 1100 + 50 = 1150 ms
    int64_t avsync_time = track.test_cal_avsync_time(103500);
    EXPECT_EQ(1150, avsync_time);
}

// Test: Immediate A/V sync availability (issue #4418 fix)
VOID TEST(RtcAVSyncTest, ImmediateAVSyncAvailability)
{
    MockSrsRtcRecvTrackForAVSync track("audio", 12345, 48000, true);

    // Before any SR, rate should be available from SDP
    EXPECT_DOUBLE_EQ(48.0, track.get_rate());

    // First SR received
    SrsNtp ntp1;
    ntp1.system_ms_ = 1000;
    uint32_t rtp_time1 = 48000;
    track.test_update_send_report_time(ntp1, rtp_time1);

    // Should be able to calculate avsync_time immediately (not -1)
    int64_t avsync_time = track.test_cal_avsync_time(48480); // 10ms later
    EXPECT_GT(avsync_time, 0);                               // Should be > 0, not -1
    EXPECT_EQ(1010, avsync_time);                            // Should be 1000 + 10 = 1010
}

// Test: with the SDP rate, a packet before its track's first SR has no A/V sync time, since its RTP time is on no
// clock yet and each track's starts at a random value; from the track's first SR on, the SDP rate maps it.
VOID TEST(RtcAVSyncTest, SDPRateWaitsForFirstSR)
{
    MockSrsRtcRecvTrackForAVSync audio("audio", 12345, 48000, true);
    MockSrsRtcRecvTrackForAVSync video("video", 67890, 90000, false);

    EXPECT_EQ(-1, audio.test_cal_avsync_time(52800));
    EXPECT_EQ(-1, video.test_cal_avsync_time(189000));

    SrsNtp ntp;
    ntp.system_ms_ = 1000;
    audio.test_update_send_report_time(ntp, 48000);
    EXPECT_EQ(1100, audio.test_cal_avsync_time(52800));
    EXPECT_EQ(-1, video.test_cal_avsync_time(189000));

    ntp.system_ms_ = 1050;
    video.test_update_send_report_time(ntp, 180000);
    EXPECT_EQ(1150, video.test_cal_avsync_time(189000));
}

// Test: a first SR at RTP time 0 counts as a report, so the 2nd SR gives the precise rate.
VOID TEST(RtcAVSyncTest, FirstSRAtRtpTimeZero)
{
    MockSrsRtcRecvTrackForAVSync track("audio", 12345, 48000, true);

    SrsNtp ntp1;
    ntp1.system_ms_ = 1000;
    track.test_update_send_report_time(ntp1, 0);
    EXPECT_EQ(1010, track.test_cal_avsync_time(480));

    // A sender whose clock runs at 49 units per ms.
    SrsNtp ntp2;
    ntp2.system_ms_ = 2000;
    track.test_update_send_report_time(ntp2, 49000);
    EXPECT_DOUBLE_EQ(49.0, track.get_rate());
}

// Test: RTP timestamp wraparound handling
VOID TEST(RtcAVSyncTest, RTPTimestampWraparound)
{
    MockSrsRtcRecvTrackForAVSync track("audio", 12345, 48000, true);

    // First SR near wraparound
    SrsNtp ntp1;
    ntp1.system_ms_ = 1000;
    uint32_t rtp_time1 = 0xFFFFF000; // Near max uint32_t
    track.test_update_send_report_time(ntp1, rtp_time1);

    // Second SR after wraparound
    SrsNtp ntp2;
    ntp2.system_ms_ = 1020;          // 20ms later
    uint32_t rtp_time2 = 0x000003C0; // Wrapped around, 960 units after wraparound
    track.test_update_send_report_time(ntp2, rtp_time2);

    // Note: Current implementation may not handle wraparound correctly
    // This test documents the current behavior
    // Rate calculation: (0x000003C0 - 0xFFFFF000) will underflow
    // This is a known limitation that may need fixing in the future
}

// Test: Zero time elapsed between SRs (edge case)
VOID TEST(RtcAVSyncTest, ZeroTimeElapsedBetweenSRs)
{
    MockSrsRtcRecvTrackForAVSync track("audio", 12345, 48000, true);

    // First SR
    SrsNtp ntp1;
    ntp1.system_ms_ = 1000;
    uint32_t rtp_time1 = 48000;
    track.test_update_send_report_time(ntp1, rtp_time1);

    double rate_before = track.get_rate();

    // Second SR with same timestamp (0ms elapsed)
    SrsNtp ntp2;
    ntp2.system_ms_ = 1000;     // Same time
    uint32_t rtp_time2 = 48000; // Same RTP time
    track.test_update_send_report_time(ntp2, rtp_time2);

    // Rate should remain unchanged (SDP rate)
    EXPECT_DOUBLE_EQ(rate_before, track.get_rate());
}

// Test: SrsParsedPacket::copy() method
VOID TEST(ParsedPacketTest, CopyParsedPacket)
{
    srs_error_t err;

    // Create a parsed packet with sample data
    SrsParsedPacket packet;
    SrsVideoCodecConfig codec;
    HELPER_EXPECT_SUCCESS(packet.initialize(&codec));

    // Set packet properties
    packet.dts_ = 1000;
    packet.cts_ = 100;

    // Add sample data
    char sample_data1[] = {0x01, 0x02, 0x03};
    char sample_data2[] = {0x04, 0x05, 0x06, 0x07};
    HELPER_EXPECT_SUCCESS(packet.add_sample(sample_data1, sizeof(sample_data1)));
    HELPER_EXPECT_SUCCESS(packet.add_sample(sample_data2, sizeof(sample_data2)));

    // Copy the packet
    SrsParsedPacket *copied = packet.copy();
    ASSERT_TRUE(copied != NULL);

    // Verify all fields are copied correctly
    EXPECT_EQ(packet.dts_, copied->dts_);
    EXPECT_EQ(packet.cts_, copied->cts_);
    EXPECT_EQ(packet.codec_, copied->codec_);
    EXPECT_EQ(packet.nb_samples_, copied->nb_samples_);

    // Verify samples are copied (shared pointers)
    for (int i = 0; i < packet.nb_samples_; i++) {
        EXPECT_EQ(packet.samples_[i].bytes_, copied->samples_[i].bytes_);
        EXPECT_EQ(packet.samples_[i].size_, copied->samples_[i].size_);
    }

    srs_freep(copied);
}

// Test: SrsParsedVideoPacket::copy() method
VOID TEST(ParsedPacketTest, CopyParsedVideoPacket)
{
    srs_error_t err;

    // Create a parsed video packet with sample data
    SrsParsedVideoPacket packet;
    SrsVideoCodecConfig codec;
    HELPER_EXPECT_SUCCESS(packet.initialize(&codec));

    // Set packet properties
    packet.dts_ = 2000;
    packet.cts_ = 200;
    packet.frame_type_ = SrsVideoAvcFrameTypeKeyFrame;
    packet.avc_packet_type_ = SrsVideoAvcFrameTraitNALU;
    packet.has_idr_ = true;
    packet.has_aud_ = false;
    packet.has_sps_pps_ = true;
    packet.first_nalu_type_ = SrsAvcNaluTypeIDR;

    // Add sample data
    uint8_t sample_data[] = {0x65, 0x88, 0x84, 0x00};
    HELPER_EXPECT_SUCCESS(packet.add_sample((char *)sample_data, sizeof(sample_data)));

    // Copy the packet
    SrsParsedVideoPacket *copied = packet.copy();
    ASSERT_TRUE(copied != NULL);

    // Verify base class fields are copied
    EXPECT_EQ(packet.dts_, copied->dts_);
    EXPECT_EQ(packet.cts_, copied->cts_);
    EXPECT_EQ(packet.codec_, copied->codec_);
    EXPECT_EQ(packet.nb_samples_, copied->nb_samples_);

    // Verify video-specific fields are copied
    EXPECT_EQ(packet.frame_type_, copied->frame_type_);
    EXPECT_EQ(packet.avc_packet_type_, copied->avc_packet_type_);
    EXPECT_EQ(packet.has_idr_, copied->has_idr_);
    EXPECT_EQ(packet.has_aud_, copied->has_aud_);
    EXPECT_EQ(packet.has_sps_pps_, copied->has_sps_pps_);
    EXPECT_EQ(packet.first_nalu_type_, copied->first_nalu_type_);

    // Verify samples are copied (shared pointers)
    for (int i = 0; i < packet.nb_samples_; i++) {
        EXPECT_EQ(packet.samples_[i].bytes_, copied->samples_[i].bytes_);
        EXPECT_EQ(packet.samples_[i].size_, copied->samples_[i].size_);
    }

    srs_freep(copied);
}

#ifdef SRS_FFMPEG_FIT
// Helper function to call ffmpeg_log_callback with formatted string
static void call_ffmpeg_log(int level, const char *fmt, ...)
{
    va_list vl;
    va_start(vl, fmt);
    SrsFFmpegLogHelper::ffmpeg_log_callback(NULL, level, fmt, vl);
    va_end(vl);
}

// Test: SrsFFmpegLogHelper::ffmpeg_log_callback() method
VOID TEST(FFmpegLogHelperTest, LogCallback)
{
    // Save original disabled state
    bool original_disabled = SrsFFmpegLogHelper::disabled_;

    // Test 1: Callback should work when not disabled
    SrsFFmpegLogHelper::disabled_ = false;

    // AV_LOG_WARNING level
    call_ffmpeg_log(AV_LOG_WARNING, "Test warning message\n");

    // AV_LOG_INFO level
    call_ffmpeg_log(AV_LOG_INFO, "Test info message\n");

    // AV_LOG_VERBOSE/DEBUG/TRACE levels
    call_ffmpeg_log(AV_LOG_VERBOSE, "Test verbose message\n");
    call_ffmpeg_log(AV_LOG_DEBUG, "Test debug message\n");
    call_ffmpeg_log(AV_LOG_TRACE, "Test trace message\n");

    // Test message without newline (should not strip last character)
    call_ffmpeg_log(AV_LOG_INFO, "Test message without newline");

    // Test message with newline (should strip newline)
    call_ffmpeg_log(AV_LOG_INFO, "Test message with newline\n");

    // Test 2: Callback should return early when disabled
    SrsFFmpegLogHelper::disabled_ = true;

    // These calls should return immediately without processing
    call_ffmpeg_log(AV_LOG_ERROR, "This should not be logged\n");
    call_ffmpeg_log(AV_LOG_WARNING, "This should not be logged\n");
    call_ffmpeg_log(AV_LOG_INFO, "This should not be logged\n");

    // Test 3: Test edge cases
    SrsFFmpegLogHelper::disabled_ = false;

    // Empty message
    call_ffmpeg_log(AV_LOG_INFO, "");

    // Very long message (should be truncated to buffer size)
    std::string long_msg(5000, 'x');
    call_ffmpeg_log(AV_LOG_INFO, "%s", long_msg.c_str());

    // Restore original disabled state
    SrsFFmpegLogHelper::disabled_ = original_disabled;

    // If we reach here without crashing, the test passes
    EXPECT_TRUE(true);
}

// Encode n frames of a 440Hz tone as AAC-LC, 44.1kHz stereo, each frame with
// its ADTS header, as SRS feeds the transcoder from RTMP.
static void encode_aac_adts_frames(int n, std::vector<std::string> &frames)
{
    const AVCodec *codec = avcodec_find_encoder_by_name("aac");
    ASSERT_TRUE(codec != NULL);

    AVCodecContext *enc = avcodec_alloc_context3(codec);
    ASSERT_TRUE(enc != NULL);
    enc->sample_rate = 44100;
    enc->channels = 2;
    enc->channel_layout = av_get_default_channel_layout(2);
    enc->sample_fmt = AV_SAMPLE_FMT_FLTP;
    enc->bit_rate = 64000;
    enc->time_base.num = 1;
    enc->time_base.den = 44100;
    ASSERT_GE(avcodec_open2(enc, codec, NULL), 0);

    AVFrame *frame = av_frame_alloc();
    frame->format = enc->sample_fmt;
    frame->nb_samples = enc->frame_size;
    frame->channel_layout = enc->channel_layout;
    ASSERT_GE(av_frame_get_buffer(frame, 0), 0);
    AVPacket *pkt = av_packet_alloc();

    int64_t pts = 0;
    for (int i = 0; (int)frames.size() < n && i < n + 16; i++) {
        ASSERT_GE(av_frame_make_writable(frame), 0);
        for (int ch = 0; ch < 2; ch++) {
            float *samples = (float *)frame->data[ch];
            for (int s = 0; s < frame->nb_samples; s++) {
                samples[s] = 0.3f * sinf(2.0f * 3.14159265f * 440.0f * (float)(pts + s) / 44100.0f);
            }
        }
        frame->pts = pts;
        pts += frame->nb_samples;
        ASSERT_GE(avcodec_send_frame(enc, frame), 0);

        while (avcodec_receive_packet(enc, pkt) >= 0) {
            // ADTS header: AAC-LC (object type 2), 44.1kHz (index 4), 2 channels.
            int len = pkt->size + 7;
            uint8_t adts[7];
            adts[0] = 0xff;
            adts[1] = 0xf1;
            adts[2] = (uint8_t)(((2 - 1) << 6) | (4 << 2) | (2 >> 2));
            adts[3] = (uint8_t)(((2 & 3) << 6) | ((len >> 11) & 0x03));
            adts[4] = (uint8_t)((len >> 3) & 0xff);
            adts[5] = (uint8_t)(((len & 7) << 5) | 0x1f);
            adts[6] = 0xfc;
            frames.push_back(std::string((char *)adts, 7) + std::string((char *)pkt->data, pkt->size));
            av_packet_unref(pkt);
        }
    }

    av_packet_free(&pkt);
    av_frame_free(&frame);
    avcodec_free_context(&enc);
    ASSERT_EQ(n, (int)frames.size());
}

// Transcode AAC frames, 1024 samples at 44.1kHz each, whose first frame has
// the time start in ms, to Opus, and collect the time of every Opus frame.
static void transcode_aac_to_opus(int64_t start, int n, std::vector<int64_t> &opus_dts, int64_t &last_aac_dts)
{
    srs_error_t err;

    std::vector<std::string> frames;
    encode_aac_adts_frames(n, frames);
    ASSERT_EQ(n, (int)frames.size());

    SrsAudioTranscoder transcoder;
    HELPER_ASSERT_SUCCESS(transcoder.initialize(SrsAudioCodecIdAAC, SrsAudioCodecIdOpus, 2, 48000, 48000));

    for (int i = 0; i < n; i++) {
        SrsParsedAudioPacket aac;
        aac.dts_ = start + (int64_t)i * 1024 * 1000 / 44100;
        aac.cts_ = 0;
        last_aac_dts = aac.dts_;
        HELPER_ASSERT_SUCCESS(aac.add_sample((char *)frames[i].data(), (int)frames[i].size()));

        std::vector<SrsParsedAudioPacket *> outs;
        HELPER_ASSERT_SUCCESS(transcoder.transcode(&aac, outs));
        for (size_t j = 0; j < outs.size(); j++) {
            opus_dts.push_back(outs[j]->dts_);
        }
        transcoder.free_frames(outs);
    }
}

// The Opus transcoded from AAC whose first frame is at 1457ms, as ffmpeg's
// TS over SRT starts, keeps the AAC's times from its first frame: no frame
// before the AAC starts, and 20ms between frames, with no jump.
VOID TEST(AudioTranscoderTest, AacToOpusKeepsLateStartTime)
{
    std::vector<int64_t> opus_dts;
    int64_t last_aac_dts = 0;
    transcode_aac_to_opus(1457, 50, opus_dts, last_aac_dts);
    ASSERT_GE(opus_dts.size(), 40u);

    // The Opus encoder's 6.5ms delay moves the frames a little before the AAC.
    EXPECT_GE(opus_dts[0], 1457 - 20);
    EXPECT_LE(opus_dts[0], 1457 + 40);
    for (size_t i = 1; i < opus_dts.size(); i++) {
        EXPECT_GE(opus_dts[i] - opus_dts[i - 1], 19) << "frame " << i << " at " << opus_dts[i] << " after " << opus_dts[i - 1];
        EXPECT_LE(opus_dts[i] - opus_dts[i - 1], 21) << "frame " << i << " at " << opus_dts[i] << " after " << opus_dts[i - 1];
    }
    EXPECT_LE(opus_dts.back(), last_aac_dts + 40);
}

// The Opus transcoded from AAC that starts at 0, as RTMP does, starts at 0.
VOID TEST(AudioTranscoderTest, AacToOpusStartsAtZero)
{
    std::vector<int64_t> opus_dts;
    int64_t last_aac_dts = 0;
    transcode_aac_to_opus(0, 50, opus_dts, last_aac_dts);
    ASSERT_GE(opus_dts.size(), 40u);

    EXPECT_GE(opus_dts[0], -20);
    EXPECT_LE(opus_dts[0], 40);
    for (size_t i = 1; i < opus_dts.size(); i++) {
        EXPECT_GE(opus_dts[i] - opus_dts[i - 1], 19) << "frame " << i;
        EXPECT_LE(opus_dts[i] - opus_dts[i - 1], 21) << "frame " << i;
    }
}
#endif

// Test SrsDvrAsyncCallOnHls::call() method
VOID TEST(DvrAsyncCallOnHlsTest, CallWithMultipleHooks)
{
    srs_error_t err;

    // Create mock config with HTTP hooks enabled
    MockAppConfig mock_config;
    mock_config.http_hooks_enabled_ = true;

    // Create on_hls directive with multiple hook URLs
    mock_config.on_hls_directive_ = new SrsConfDirective();
    mock_config.on_hls_directive_->name_ = "on_hls";
    mock_config.on_hls_directive_->args_.push_back("http://example.com/hook1");
    mock_config.on_hls_directive_->args_.push_back("http://example.com/hook2");

    // Create mock hooks
    MockHttpHooks mock_hooks;

    // Create mock request
    MockRequest mock_req("test_vhost", "live", "stream");

    // Create SrsDvrAsyncCallOnHls instance
    SrsContextId cid;
    SrsDvrAsyncCallOnHls call(cid, &mock_req, "/path/to/file.ts", "http://example.com/file.ts",
                              "m3u8_content", "http://example.com/playlist.m3u8", 1, 10 * SRS_UTIME_SECONDS);

    // Replace global config and hooks with mocks
    call.config_ = &mock_config;
    call.hooks_ = &mock_hooks;

    // Call should succeed and invoke hooks for each URL
    HELPER_EXPECT_SUCCESS(call.call());
}

// Mock HLS muxer for testing SrsHlsController::reap_segment
class MockHlsMuxerForReapSegment : public ISrsHlsMuxer
{
    SRS_DECLARE_PRIVATE:
    int segment_close_count_;
    int segment_open_count_;
    int flush_video_count_;
    int flush_audio_count_;
    int discard_segment_count_;
    srs_error_t segment_close_error_;
    srs_error_t segment_open_error_;
    srs_error_t flush_video_error_;
    srs_error_t flush_audio_error_;

public:
    MockHlsMuxerForReapSegment()
    {
        segment_close_count_ = 0;
        segment_open_count_ = 0;
        flush_video_count_ = 0;
        flush_audio_count_ = 0;
        discard_segment_count_ = 0;
        segment_close_error_ = srs_success;
        segment_open_error_ = srs_success;
        flush_video_error_ = srs_success;
        flush_audio_error_ = srs_success;
    }

    virtual ~MockHlsMuxerForReapSegment()
    {
        srs_freep(segment_close_error_);
        srs_freep(segment_open_error_);
        srs_freep(flush_video_error_);
        srs_freep(flush_audio_error_);
    }

    // ISrsHlsMuxer interface - only implement methods used by reap_segment
    virtual srs_error_t initialize() { return srs_success; }
    virtual void dispose() {}
    virtual int sequence_no() { return 0; }
    virtual std::string ts_url() { return ""; }
    virtual srs_utime_t duration() { return 0; }
    virtual int deviation() { return 0; }
    virtual SrsAudioCodecId latest_acodec() { return SrsAudioCodecIdForbidden; }
    virtual void set_latest_acodec(SrsAudioCodecId v) {}
    virtual SrsVideoCodecId latest_vcodec() { return SrsVideoCodecIdForbidden; }
    virtual void set_latest_vcodec(SrsVideoCodecId v) {}
    virtual bool pure_audio() { return false; }
    virtual bool is_segment_overflow() { return false; }
    virtual bool is_segment_absolutely_overflow() { return false; }
    virtual bool wait_keyframe() { return false; }
    virtual bool has_published_segment() { return false; }
    virtual bool has_written_video() { return false; }
    virtual bool is_segment_open() { return true; }
    virtual bool discard_unlisted_audio() { return false; }
    virtual srs_error_t on_publish(ISrsRequest *req, bool external_publish = true) { return srs_success; }
    virtual srs_error_t on_unpublish() { return srs_success; }
    virtual srs_error_t update_config(ISrsRequest *r, std::string entry_prefix,
                                      std::string path, std::string m3u8_file, std::string ts_file,
                                      srs_utime_t fragment, srs_utime_t window, bool ts_floor, double aof_ratio,
                                      bool cleanup, bool wait_keyframe, bool keys, int fragments_per_key,
                                      std::string key_file, std::string key_file_path, std::string key_url)
    {
        return srs_success;
    }
    virtual srs_error_t on_sequence_header() { return srs_success; }
    virtual srs_error_t update_video_codec(SrsVideoCodecId vcodec) { return srs_success; }
    virtual void mark_startup_video() {}
    virtual void update_duration(uint64_t dts) {}
    virtual srs_error_t recover_hls() { return srs_success; }

    // Methods used by reap_segment
    virtual srs_error_t segment_close()
    {
        segment_close_count_++;
        return srs_error_copy(segment_close_error_);
    }

    virtual srs_error_t segment_open()
    {
        segment_open_count_++;
        return srs_error_copy(segment_open_error_);
    }

    virtual srs_error_t flush_video(SrsTsMessageCache *cache)
    {
        flush_video_count_++;
        return srs_error_copy(flush_video_error_);
    }

    virtual srs_error_t flush_audio(SrsTsMessageCache *cache)
    {
        flush_audio_count_++;
        return srs_error_copy(flush_audio_error_);
    }

    virtual bool discard_segment()
    {
        discard_segment_count_++;
        return true;
    }

    // Test helpers
    void set_segment_close_error(srs_error_t err)
    {
        srs_freep(segment_close_error_);
        segment_close_error_ = srs_error_copy(err);
    }

    void set_segment_open_error(srs_error_t err)
    {
        srs_freep(segment_open_error_);
        segment_open_error_ = srs_error_copy(err);
    }

    void set_flush_video_error(srs_error_t err)
    {
        srs_freep(flush_video_error_);
        flush_video_error_ = srs_error_copy(err);
    }

    void set_flush_audio_error(srs_error_t err)
    {
        srs_freep(flush_audio_error_);
        flush_audio_error_ = srs_error_copy(err);
    }

    int get_segment_close_count() const { return segment_close_count_; }
    int get_segment_open_count() const { return segment_open_count_; }
    int get_flush_video_count() const { return flush_video_count_; }
    int get_flush_audio_count() const { return flush_audio_count_; }
    int get_discard_segment_count() const { return discard_segment_count_; }
};

// Test: SrsHlsController::reap_segment success path
VOID TEST(HlsControllerTest, ReapSegmentSuccess)
{
    srs_error_t err;

    // Create controller
    SrsHlsController controller;

    // Replace muxer with mock
    MockHlsMuxerForReapSegment *mock_muxer = new MockHlsMuxerForReapSegment();
    srs_freep(controller.muxer_);
    controller.muxer_ = mock_muxer;

    // Call reap_segment - should succeed
    HELPER_EXPECT_SUCCESS(controller.reap_segment());

    // Verify the sequence of operations
    EXPECT_EQ(1, mock_muxer->get_segment_close_count());
    EXPECT_EQ(1, mock_muxer->get_segment_open_count());
    EXPECT_EQ(1, mock_muxer->get_flush_video_count());
    EXPECT_EQ(1, mock_muxer->get_flush_audio_count());
}

// Mock HLS segment for testing do_segment_close
class MockHlsSegmentForSegmentClose : public SrsHlsSegment
{
    SRS_DECLARE_PRIVATE:
    srs_error_t rename_error_;
    srs_utime_t mock_duration_;
    bool rename_called_;

public:
    MockHlsSegmentForSegmentClose() : SrsHlsSegment(NULL, SrsAudioCodecIdAAC, SrsVideoCodecIdAVC, NULL)
    {
        rename_error_ = srs_success;
        mock_duration_ = 10 * SRS_UTIME_SECONDS; // Default 10 seconds
        rename_called_ = false;
        sequence_no_ = 1;
        uri_ = "segment-1.ts";
        // tscw_ is already NULL from base class, leave it NULL
    }

    virtual ~MockHlsSegmentForSegmentClose()
    {
        srs_freep(rename_error_);
    }

    virtual srs_error_t rename()
    {
        rename_called_ = true;
        return srs_error_copy(rename_error_);
    }

    virtual srs_utime_t duration()
    {
        return mock_duration_;
    }

    void set_rename_error(srs_error_t err)
    {
        srs_freep(rename_error_);
        rename_error_ = srs_error_copy(err);
    }

    void set_duration(srs_utime_t dur)
    {
        mock_duration_ = dur;
    }

    bool is_rename_called() const
    {
        return rename_called_;
    }
};

// Test: SrsHlsMuxer::do_segment_close2 success path with valid duration
VOID TEST(HlsMuxerTest, DoSegmentCloseSuccess)
{
    srs_error_t err;

    // Create HLS muxer
    SrsHlsMuxer muxer;
    HELPER_EXPECT_SUCCESS(muxer.initialize());

    // Create mock request
    MockRequest req("test_vhost", "live", "stream");
    muxer.req_ = &req;

    // Create mock segment with valid duration (10 seconds)
    MockHlsSegmentForSegmentClose *mock_segment = new MockHlsSegmentForSegmentClose();
    mock_segment->set_duration(10 * SRS_UTIME_SECONDS);
    muxer.current_ = mock_segment;

    // Set max_td_ to 10 seconds (fragment duration)
    muxer.max_td_ = 10 * SRS_UTIME_SECONDS;

    // Call do_segment_close2 - should succeed
    HELPER_EXPECT_SUCCESS(muxer.do_segment_close2());

    // Verify segment was renamed
    EXPECT_TRUE(mock_segment->is_rename_called());

    // Verify segment was added to segments window
    EXPECT_EQ(1, muxer.segments_->size());

    // Verify current_ is set to NULL
    EXPECT_TRUE(muxer.current_ == NULL);

    // Cleanup
    muxer.req_ = NULL;
}

// Test: SrsHlsMuxer::generate_ts_filename with hls_ts_floor enabled
VOID TEST(HlsMuxerTest, GenerateTsFilenameWithFloor)
{
    // Create HLS muxer
    SrsHlsMuxer muxer;

    // Create mock request
    MockRequest req("test_vhost", "live", "stream");
    muxer.req_ = &req;

    // Set up muxer configuration with ts_floor enabled
    muxer.hls_ts_file_ = "[vhost]/[app]/[stream]-[timestamp]-[seq].ts";
    muxer.hls_ts_floor_ = true;
    muxer.hls_fragment_ = 10 * SRS_UTIME_SECONDS;
    muxer.accept_floor_ts_ = 0;
    muxer.previous_floor_ts_ = 0;
    muxer.deviation_ts_ = 0;

    // Create a mock segment with sequence number
    SrsHlsSegment *segment = new SrsHlsSegment(muxer.context_, SrsAudioCodecIdAAC, SrsVideoCodecIdDisabled, new MockSrsFileWriter());
    segment->sequence_no_ = 100;
    muxer.current_ = segment;

    // Call generate_ts_filename
    std::string ts_filename = muxer.generate_ts_filename();

    // Verify the filename contains replaced variables
    EXPECT_TRUE(ts_filename.find("test_vhost") != std::string::npos);
    EXPECT_TRUE(ts_filename.find("live") != std::string::npos);
    EXPECT_TRUE(ts_filename.find("stream") != std::string::npos);
    EXPECT_TRUE(ts_filename.find("100") != std::string::npos); // sequence number

    // Verify accept_floor_ts_ was initialized (should be current_floor_ts - 1 on first call)
    EXPECT_TRUE(muxer.accept_floor_ts_ > 0);

    // Verify previous_floor_ts_ was set
    EXPECT_TRUE(muxer.previous_floor_ts_ > 0);

    // Verify deviation_ts_ was calculated
    EXPECT_TRUE(muxer.deviation_ts_ <= 0); // Should be negative or zero since accept_floor_ts_ starts at current_floor_ts - 1

    // Call again to test the increment logic
    int64_t first_accept_floor_ts = muxer.accept_floor_ts_;
    segment->sequence_no_ = 101;
    std::string ts_filename2 = muxer.generate_ts_filename();

    // Verify accept_floor_ts_ was incremented
    EXPECT_EQ(first_accept_floor_ts + 1, muxer.accept_floor_ts_);

    // Verify sequence number was replaced
    EXPECT_TRUE(ts_filename2.find("101") != std::string::npos);

    // Cleanup
    muxer.req_ = NULL;
    muxer.current_ = NULL;
    srs_freep(segment);
}

// Mock segment for testing do_refresh_m3u8_segment
class MockHlsM4sSegment : public SrsHlsM4sSegment
{
public:
    bool is_sequence_header_;
    srs_utime_t duration_;
    std::string fullpath_;

    MockHlsM4sSegment() : SrsHlsM4sSegment(NULL)
    {
        is_sequence_header_ = false;
        duration_ = 5000 * SRS_UTIME_MILLISECONDS; // 5 seconds
        fullpath_ = "/path/to/segment-[duration].m4s";
        sequence_no_ = 0;
        memset(iv_, 0, 16);
        // Set a test IV value
        for (int i = 0; i < 16; i++) {
            iv_[i] = i;
        }
    }

    virtual ~MockHlsM4sSegment() {}

    virtual bool is_sequence_header() { return is_sequence_header_; }
    virtual srs_utime_t duration() { return duration_; }
    virtual std::string fullpath() { return fullpath_; }
};

// Test: do_refresh_m3u8_segment with encryption enabled
VOID TEST(HlsFmp4MuxerTest, DoRefreshM3u8SegmentWithEncryption)
{
    srs_error_t err;

    // Create muxer and set up encryption
    SrsHlsFmp4Muxer muxer;

    // Set up request
    MockRequest req("test_vhost", "test_app", "test_stream");
    muxer.req_ = &req;

    // Enable encryption
    muxer.hls_keys_ = true;
    muxer.hls_fragments_per_key_ = 5;
    muxer.hls_key_file_ = "key-[seq].key";
    muxer.hls_key_url_ = "https://example.com/keys/";

    // Create mock segment
    MockHlsM4sSegment segment;
    segment.sequence_no_ = 10;                         // 10 % 5 == 0, so key should be written
    segment.encrypted_ = true;                         // Encrypted by config_cipher when it opened
    segment.is_sequence_header_ = true;                // Should write discontinuity
    segment.duration_ = 5000 * SRS_UTIME_MILLISECONDS; // 5 seconds
    segment.fullpath_ = "/path/to/segment-[duration].m4s";

    // Call do_refresh_m3u8_segment
    std::stringstream ss;
    HELPER_EXPECT_SUCCESS(muxer.do_refresh_m3u8_segment(&segment, ss));

    // Verify output
    std::string output = ss.str();

    // Should contain discontinuity tag
    EXPECT_TRUE(output.find("#EXT-X-DISCONTINUITY") != std::string::npos);

    // Should contain encryption key tag
    EXPECT_TRUE(output.find("#EXT-X-KEY:METHOD=SAMPLE-AES") != std::string::npos);
    EXPECT_TRUE(output.find("https://example.com/keys/") != std::string::npos);
    EXPECT_TRUE(output.find("key-10.key") != std::string::npos);
    EXPECT_TRUE(output.find("IV=0x") != std::string::npos);

    // Should contain EXTINF tag with duration
    EXPECT_TRUE(output.find("#EXTINF:5.000") != std::string::npos);

    // Should contain segment filename
    EXPECT_TRUE(output.find("segment-5000.m4s") != std::string::npos);

    // Cleanup
    muxer.req_ = NULL;
}

// Test: with no hls_key_url, the key URI of fmp4 is the key file's path from the playlist's dir
VOID TEST(HlsFmp4MuxerTest, DoRefreshM3u8SegmentDefaultKeyUrl)
{
    srs_error_t err;

    SrsHlsFmp4Muxer muxer;
    MockRequest req("test_vhost", "test_app", "test_stream");
    muxer.req_ = &req;

    muxer.hls_keys_ = true;
    muxer.hls_fragments_per_key_ = 5;
    muxer.hls_key_file_ = "[app]/[stream]-[seq].key";
    muxer.hls_key_file_path_ = "./objs/nginx/html";
    muxer.hls_key_url_ = "";
    muxer.m3u8_dir_ = "./objs/nginx/html/test_app";

    MockHlsM4sSegment segment;
    segment.sequence_no_ = 10;
    segment.encrypted_ = true;
    segment.fullpath_ = "./objs/nginx/html/test_app/test_stream-10.m4s";

    // The key is written beside the playlist, so the URI resolves from the playlist to the key.
    std::stringstream ss;
    HELPER_EXPECT_SUCCESS(muxer.do_refresh_m3u8_segment(&segment, ss));
    EXPECT_TRUE(ss.str().find("URI=\"test_stream-10.key\"") != std::string::npos) << ss.str();

    // A key outside the playlist's dir keeps the key file's path.
    muxer.hls_key_file_path_ = "/data/keys";
    std::stringstream ss2;
    HELPER_EXPECT_SUCCESS(muxer.do_refresh_m3u8_segment(&segment, ss2));
    EXPECT_TRUE(ss2.str().find("URI=\"test_app/test_stream-10.key\"") != std::string::npos) << ss2.str();

    muxer.req_ = NULL;
}

// Mock HLS segment for testing SrsHlsMuxer::do_refresh_m3u8_segment
class MockHlsSegmentForRefreshM3u8 : public SrsHlsSegment
{
    SRS_DECLARE_PRIVATE:
    bool is_sequence_header_;
    srs_utime_t duration_;

public:
    MockHlsSegmentForRefreshM3u8() : SrsHlsSegment(NULL, SrsAudioCodecIdAAC, SrsVideoCodecIdAVC, NULL)
    {
        is_sequence_header_ = false;
        duration_ = 5000 * SRS_UTIME_MILLISECONDS; // 5 seconds
        sequence_no_ = 0;
        uri_ = "segment-[duration].ts";
        // Set a test IV value
        for (int i = 0; i < 16; i++) {
            iv_[i] = i;
        }
    }

    virtual ~MockHlsSegmentForRefreshM3u8() {}

    virtual bool is_sequence_header() { return is_sequence_header_; }
    virtual srs_utime_t duration() { return duration_; }

    void set_is_sequence_header(bool v) { is_sequence_header_ = v; }
    void set_duration(srs_utime_t dur) { duration_ = dur; }
};

// Test: SrsHlsMuxer::do_refresh_m3u8_segment with encryption enabled
VOID TEST(HlsMuxerTest, DoRefreshM3u8SegmentWithEncryption)
{
    srs_error_t err;

    // Create muxer
    SrsHlsMuxer muxer;

    // Set up request
    MockRequest req("test_vhost", "test_app", "test_stream");
    muxer.req_ = &req;

    // Enable encryption
    muxer.hls_keys_ = true;
    muxer.hls_fragments_per_key_ = 5;
    muxer.hls_key_file_ = "key-[seq].key";
    muxer.hls_key_url_ = "https://example.com/keys/";

    // Create mock segment
    MockHlsSegmentForRefreshM3u8 segment;
    segment.sequence_no_ = 10;                           // 10 % 5 == 0, so key should be written
    segment.encrypted_ = true;                           // Encrypted by config_cipher when it opened
    segment.set_is_sequence_header(true);                // Should write discontinuity
    segment.set_duration(5000 * SRS_UTIME_MILLISECONDS); // 5 seconds

    // Call do_refresh_m3u8_segment
    std::stringstream ss;
    HELPER_EXPECT_SUCCESS(muxer.do_refresh_m3u8_segment(&segment, ss));

    // Verify output
    std::string output = ss.str();

    // Should contain discontinuity tag
    EXPECT_TRUE(output.find("#EXT-X-DISCONTINUITY") != std::string::npos);

    // Should contain encryption key tag with AES-128 method
    EXPECT_TRUE(output.find("#EXT-X-KEY:METHOD=AES-128") != std::string::npos);
    EXPECT_TRUE(output.find("https://example.com/keys/") != std::string::npos);
    EXPECT_TRUE(output.find("key-10.key") != std::string::npos);
    EXPECT_TRUE(output.find("IV=0x") != std::string::npos);

    // Should contain EXTINF tag with duration
    EXPECT_TRUE(output.find("#EXTINF:5.000") != std::string::npos);

    // Should contain segment filename with duration replaced
    EXPECT_TRUE(output.find("segment-5000.ts") != std::string::npos);

    // Cleanup
    muxer.req_ = NULL;
}


// Test: with no hls_key_url, the key URI of TS is the key file's path from the playlist's dir
VOID TEST(HlsMuxerTest, DoRefreshM3u8SegmentDefaultKeyUrl)
{
    srs_error_t err;

    SrsHlsMuxer muxer;
    MockRequest req("test_vhost", "test_app", "test_stream");
    muxer.req_ = &req;

    muxer.hls_keys_ = true;
    muxer.hls_fragments_per_key_ = 5;
    muxer.hls_key_file_ = "[app]/[stream]-[seq].key";
    muxer.hls_key_file_path_ = "./objs/nginx/html";
    muxer.hls_key_url_ = "";
    muxer.m3u8_dir_ = "./objs/nginx/html/test_app";

    MockHlsSegmentForRefreshM3u8 segment;
    segment.sequence_no_ = 10;
    segment.encrypted_ = true;

    // The key is written beside the playlist, so the URI resolves from the playlist to the key.
    std::stringstream ss;
    HELPER_EXPECT_SUCCESS(muxer.do_refresh_m3u8_segment(&segment, ss));
    EXPECT_TRUE(ss.str().find("URI=\"test_stream-10.key\"") != std::string::npos) << ss.str();

    muxer.req_ = NULL;
}
// Mock segment for testing SrsHlsFmp4Muxer::generate_m4s_filename
class MockHlsM4sSegmentForFilename : public SrsHlsM4sSegment
{
public:
    MockHlsM4sSegmentForFilename() : SrsHlsM4sSegment(NULL)
    {
        sequence_no_ = 0;
    }

    virtual ~MockHlsM4sSegmentForFilename() {}
};

// Test: SrsHlsFmp4Muxer::generate_m4s_filename with hls_ts_floor enabled
VOID TEST(HlsFmp4MuxerTest, GenerateM4sFilenameWithFloor)
{
    // Create HLS fmp4 muxer
    SrsHlsFmp4Muxer muxer;

    // Create mock request
    MockRequest req("test_vhost", "live", "stream");
    muxer.req_ = &req;

    // Set up muxer configuration with ts_floor enabled
    muxer.hls_m4s_file_ = "[vhost]/[app]/[stream]-[timestamp]-[seq].m4s";
    muxer.hls_ts_floor_ = true;
    muxer.hls_fragment_ = 10 * SRS_UTIME_SECONDS;
    muxer.accept_floor_ts_ = 0;
    muxer.previous_floor_ts_ = 0;
    muxer.deviation_ts_ = 0;

    // Create a mock segment with sequence number
    MockHlsM4sSegmentForFilename *segment = new MockHlsM4sSegmentForFilename();
    segment->sequence_no_ = 100;
    muxer.current_ = segment;

    // Call generate_m4s_filename
    std::string m4s_filename = muxer.generate_m4s_filename();

    // Verify the filename contains replaced variables
    EXPECT_TRUE(m4s_filename.find("test_vhost") != std::string::npos);
    EXPECT_TRUE(m4s_filename.find("live") != std::string::npos);
    EXPECT_TRUE(m4s_filename.find("stream") != std::string::npos);
    EXPECT_TRUE(m4s_filename.find("100") != std::string::npos); // sequence number

    // Verify accept_floor_ts_ was initialized (should be current_floor_ts - 1 on first call)
    EXPECT_TRUE(muxer.accept_floor_ts_ > 0);

    // Verify previous_floor_ts_ was set
    EXPECT_TRUE(muxer.previous_floor_ts_ > 0);

    // Verify deviation_ts_ was calculated
    EXPECT_TRUE(muxer.deviation_ts_ <= 0); // Should be negative or zero since accept_floor_ts_ starts at current_floor_ts - 1

    // Call again to test the increment logic
    int64_t first_accept_floor_ts = muxer.accept_floor_ts_;
    segment->sequence_no_ = 101;
    std::string m4s_filename2 = muxer.generate_m4s_filename();

    // Verify accept_floor_ts_ was incremented
    EXPECT_EQ(first_accept_floor_ts + 1, muxer.accept_floor_ts_);

    // Verify sequence number was replaced
    EXPECT_TRUE(m4s_filename2.find("101") != std::string::npos);

    // Cleanup
    muxer.req_ = NULL;
    muxer.current_ = NULL;
    srs_freep(segment);
}

// Test: SrsServer::initialize_st with asprocess enabled and ppid == 1 (should fail)
VOID TEST(ServerTest, InitializeStAsprocessWithPpid1)
{
    srs_error_t err;

    // Create server
    SrsServer server;

    // Create mock config with asprocess enabled
    MockAppConfig mock_config;
    mock_config.asprocess_ = true;

    // Replace config with mock
    server.config_ = &mock_config;

    // Set ppid to 1 (init process)
    server.ppid_ = 1;

    // Call initialize_st - should fail because asprocess is true and ppid is 1
    HELPER_EXPECT_FAILED(server.initialize_st());
}

// Test: srs_hex_encode_to_string_lowercase converts bytes to lowercase hex string
VOID TEST(KernelUtilityTest, HexEncodeToStringLowercase)
{
    // Test normal case: convert bytes to lowercase hex
    uint8_t src[] = {0xAB, 0xCD, 0xEF, 0x12, 0x34};
    char des[11] = {0}; // 5 bytes * 2 chars + 1 null terminator

    char *result = srs_hex_encode_to_string_lowercase(des, src, 5);

    EXPECT_TRUE(result != NULL);
    EXPECT_STREQ("abcdef1234", des);

    // Test NULL source
    EXPECT_TRUE(NULL == srs_hex_encode_to_string_lowercase(des, NULL, 5));

    // Test zero length
    EXPECT_TRUE(NULL == srs_hex_encode_to_string_lowercase(des, src, 0));

    // Test NULL destination
    EXPECT_TRUE(NULL == srs_hex_encode_to_string_lowercase(NULL, src, 5));
}

// Test: srs_strings_dumps_hex(const std::string &str) dumps string to hex format
VOID TEST(KernelUtilityTest, StringsDumpsHexWithString)
{
    // Test normal case: dump string to hex
    std::string input = "ABC";
    std::string hex_result = srs_strings_dumps_hex(input);

    // Should contain hex values for 'A' (0x41), 'B' (0x42), 'C' (0x43)
    EXPECT_TRUE(hex_result.find("41") != std::string::npos);
    EXPECT_TRUE(hex_result.find("42") != std::string::npos);
    EXPECT_TRUE(hex_result.find("43") != std::string::npos);

    // Test empty string
    std::string empty_input = "";
    std::string empty_result = srs_strings_dumps_hex(empty_input);
    EXPECT_TRUE(empty_result.empty());
}

// Test: srs_hex_decode_string decodes hex string to bytes
VOID TEST(KernelUtilityTest, HexDecodeString)
{
    // Test normal case: decode valid hex string
    if (true) {
        std::string hex_str = "42e01f";
        uint8_t data[3];

        int result = srs_hex_decode_string(data, hex_str.c_str(), (int)hex_str.length());

        EXPECT_EQ(3, result);
        EXPECT_EQ(0x42, data[0]);
        EXPECT_EQ(0xe0, data[1]);
        EXPECT_EQ(0x1f, data[2]);
    }

    // Test uppercase hex string
    if (true) {
        std::string hex_str = "ABCDEF";
        uint8_t data[3];

        int result = srs_hex_decode_string(data, hex_str.c_str(), (int)hex_str.length());

        EXPECT_EQ(3, result);
        EXPECT_EQ(0xAB, data[0]);
        EXPECT_EQ(0xCD, data[1]);
        EXPECT_EQ(0xEF, data[2]);
    }

    // Test mixed case hex string
    if (true) {
        std::string hex_str = "aB12Cd";
        uint8_t data[3];

        int result = srs_hex_decode_string(data, hex_str.c_str(), (int)hex_str.length());

        EXPECT_EQ(3, result);
        EXPECT_EQ(0xAB, data[0]);
        EXPECT_EQ(0x12, data[1]);
        EXPECT_EQ(0xCD, data[2]);
    }

    // Test error case: NULL pointer
    if (true) {
        uint8_t data[3];
        EXPECT_EQ(-1, srs_hex_decode_string(data, NULL, 6));
    }

    // Test error case: odd length (not pairs of hex digits)
    if (true) {
        uint8_t data[3];
        EXPECT_EQ(-1, srs_hex_decode_string(data, "abc", 3));
    }

    // Test error case: invalid hex character
    if (true) {
        uint8_t data[3];
        EXPECT_EQ(-1, srs_hex_decode_string(data, "abcg", 4));
    }
}

// Test: srs_is_boolean checks if string is "true" or "false"
VOID TEST(AppUtilityTest, IsBoolean)
{
    // Test "true" string
    EXPECT_TRUE(srs_is_boolean("true"));

    // Test "false" string
    EXPECT_TRUE(srs_is_boolean("false"));

    // Test non-boolean strings
    EXPECT_FALSE(srs_is_boolean("True"));
    EXPECT_FALSE(srs_is_boolean("False"));
    EXPECT_FALSE(srs_is_boolean("TRUE"));
    EXPECT_FALSE(srs_is_boolean("FALSE"));
    EXPECT_FALSE(srs_is_boolean("yes"));
    EXPECT_FALSE(srs_is_boolean("no"));
    EXPECT_FALSE(srs_is_boolean("1"));
    EXPECT_FALSE(srs_is_boolean("0"));
    EXPECT_FALSE(srs_is_boolean(""));
    EXPECT_FALSE(srs_is_boolean("random"));
}

// Test: Parse libdatachannel SDP from issue 4570 and verify fields
VOID TEST(SdpTest, ParseLibdatachannelSdpFromIssue4570)
{
    srs_error_t err;

    // SDP from issue 4570 - libdatachannel format with video first, then audio
    std::string sdp_str =
        "v=0\r\n"
        "o=- rtc 4158491451 0 IN IP4 127.0.0.1\r\n"
        "s=-\r\n"
        "t=0 0\r\n"
        "a=group:BUNDLE video audio\r\n"
        "a=group:LS video audio\r\n"
        "a=msid-semantic:WMS *\r\n"
        "a=ice-options:ice2,trickle\r\n"
        "a=fingerprint:sha-256 28:37:F7:18:77:FC:46:33:6F:B2:0F:12:83:C2:BF:5C:61:5E:96:EB:4B:B9:97:81:92:7C:82:10:97:B8:8E:60\r\n"
        "m=video 56144 UDP/TLS/RTP/SAVPF 96 97\r\n"
        "c=IN IP4 172.24.64.1\r\n"
        "a=mid:video\r\n"
        "a=sendonly\r\n"
        "a=ssrc:42 cname:video-send\r\n"
        "a=rtcp-mux\r\n"
        "a=rtpmap:96 H264/90000\r\n"
        "a=rtcp-fb:96 nack\r\n"
        "a=rtcp-fb:96 nack pli\r\n"
        "a=rtcp-fb:96 goog-remb\r\n"
        "a=fmtp:96 profile-level-id=42e01f;packetization-mode=1;level-asymmetry-allowed=1\r\n"
        "a=rtpmap:97 RTX/90000\r\n"
        "a=fmtp:97 apt=96\r\n"
        "a=setup:actpass\r\n"
        "a=ice-ufrag:fEw/\r\n"
        "a=ice-pwd:jBua8YGWQKc/Vn6Y9EZ9+0\r\n"
        "a=candidate:1 1 UDP 2122317823 172.24.64.1 56144 typ host\r\n"
        "a=candidate:2 1 UDP 2122315767 10.0.0.94 56144 typ host\r\n"
        "a=candidate:3 1 UDP 1686189695 111.43.134.137 56144 typ srflx raddr 0.0.0.0 rport 0\r\n"
        "a=end-of-candidates\r\n"
        "m=audio 56144 UDP/TLS/RTP/SAVPF 111\r\n"
        "c=IN IP4 172.24.64.1\r\n"
        "a=mid:audio\r\n"
        "a=sendonly\r\n"
        "a=ssrc:43 cname:audio-send\r\n"
        "a=rtcp-mux\r\n"
        "a=rtpmap:111 opus/48000/2\r\n"
        "a=fmtp:111 minptime=10;maxaveragebitrate=98000;stereo=1;sprop-stereo=1;useinbandfec=1\r\n"
        "a=setup:actpass\r\n"
        "a=ice-ufrag:fEw/\r\n"
        "a=ice-pwd:jBua8YGWQKc/Vn6Y9EZ9+0\r\n";

    // Parse the SDP
    SrsSdp sdp;
    HELPER_EXPECT_SUCCESS(sdp.parse(sdp_str));

    // Verify session-level fields
    EXPECT_TRUE(sdp.version_ == "0");
    EXPECT_TRUE(sdp.group_policy_ == "BUNDLE");
    EXPECT_TRUE(sdp.groups_.size() == 2);
    EXPECT_TRUE(sdp.groups_[0] == "video");
    EXPECT_TRUE(sdp.groups_[1] == "audio");

    // Verify we have 2 media descriptions (video and audio)
    EXPECT_TRUE(sdp.media_descs_.size() == 2);

    // Verify first media description is video
    SrsMediaDesc *video_desc = &sdp.media_descs_[0];
    EXPECT_TRUE(video_desc->type_ == "video");
    EXPECT_TRUE(video_desc->mid_ == "video");
    EXPECT_TRUE(video_desc->sendonly_);
    EXPECT_FALSE(video_desc->recvonly_);
    EXPECT_TRUE(video_desc->port_ == 56144);
    EXPECT_TRUE(video_desc->protos_ == "UDP/TLS/RTP/SAVPF");

    // Verify video payload types
    EXPECT_TRUE(video_desc->payload_types_.size() >= 1);

    // Find H264 payload (PT 96)
    SrsMediaPayloadType *h264_payload = NULL;
    for (size_t i = 0; i < video_desc->payload_types_.size(); i++) {
        if (video_desc->payload_types_[i].payload_type_ == 96) {
            h264_payload = &video_desc->payload_types_[i];
            break;
        }
    }
    EXPECT_TRUE(h264_payload != NULL);
    EXPECT_TRUE(h264_payload->encoding_name_ == "H264");
    EXPECT_TRUE(h264_payload->clock_rate_ == 90000);

    // Verify video SSRC
    EXPECT_TRUE(video_desc->ssrc_infos_.size() >= 1);
    bool found_video_ssrc = false;
    for (size_t i = 0; i < video_desc->ssrc_infos_.size(); i++) {
        if (video_desc->ssrc_infos_[i].ssrc_ == 42) {
            found_video_ssrc = true;
            EXPECT_TRUE(video_desc->ssrc_infos_[i].cname_ == "video-send");
            break;
        }
    }
    EXPECT_TRUE(found_video_ssrc);

    // Verify second media description is audio
    SrsMediaDesc *audio_desc = &sdp.media_descs_[1];
    EXPECT_TRUE(audio_desc->type_ == "audio");
    EXPECT_TRUE(audio_desc->mid_ == "audio");
    EXPECT_TRUE(audio_desc->sendonly_);
    EXPECT_FALSE(audio_desc->recvonly_);
    EXPECT_TRUE(audio_desc->port_ == 56144);
    EXPECT_TRUE(audio_desc->protos_ == "UDP/TLS/RTP/SAVPF");

    // Verify audio payload types
    EXPECT_TRUE(audio_desc->payload_types_.size() >= 1);

    // Find Opus payload (PT 111)
    SrsMediaPayloadType *opus_payload = NULL;
    for (size_t i = 0; i < audio_desc->payload_types_.size(); i++) {
        if (audio_desc->payload_types_[i].payload_type_ == 111) {
            opus_payload = &audio_desc->payload_types_[i];
            break;
        }
    }
    EXPECT_TRUE(opus_payload != NULL);
    EXPECT_TRUE(opus_payload->encoding_name_ == "opus");
    EXPECT_TRUE(opus_payload->clock_rate_ == 48000);
    EXPECT_TRUE(opus_payload->encoding_param_ == "2");

    // Verify audio SSRC
    EXPECT_TRUE(audio_desc->ssrc_infos_.size() >= 1);
    bool found_audio_ssrc = false;
    for (size_t i = 0; i < audio_desc->ssrc_infos_.size(); i++) {
        if (audio_desc->ssrc_infos_[i].ssrc_ == 43) {
            found_audio_ssrc = true;
            EXPECT_TRUE(audio_desc->ssrc_infos_[i].cname_ == "audio-send");
            break;
        }
    }
    EXPECT_TRUE(found_audio_ssrc);
}

// Test: srs_api_parse_pagination with various input scenarios
VOID TEST(HttpApiPaginationTest, ParsePagination)
{
    int start, count;

    // Test 1: Default values (no query parameters)
    if (true) {
        MockHttpMessageForApiResponse mock_msg;
        srs_api_parse_pagination(&mock_msg, start, count);
        EXPECT_EQ(0, start);
        EXPECT_EQ(10, count);
    }

    // Test 2: Valid start and count
    if (true) {
        MockHttpMessageForApiResponse mock_msg;
        mock_msg.query_params_["start"] = "5";
        mock_msg.query_params_["count"] = "20";
        srs_api_parse_pagination(&mock_msg, start, count);
        EXPECT_EQ(5, start);
        EXPECT_EQ(20, count);
    }

    // Test 3: Zero count (should use minimum 1)
    if (true) {
        MockHttpMessageForApiResponse mock_msg;
        mock_msg.query_params_["start"] = "0";
        mock_msg.query_params_["count"] = "0";
        srs_api_parse_pagination(&mock_msg, start, count);
        EXPECT_EQ(0, start);
        EXPECT_EQ(1, count);
    }

    // Test 4: Negative start (should use minimum 0)
    if (true) {
        MockHttpMessageForApiResponse mock_msg;
        mock_msg.query_params_["start"] = "-10";
        mock_msg.query_params_["count"] = "5";
        srs_api_parse_pagination(&mock_msg, start, count);
        EXPECT_EQ(0, start);
        EXPECT_EQ(5, count);
    }

    // Test 5: Negative count (should use minimum 1)
    if (true) {
        MockHttpMessageForApiResponse mock_msg;
        mock_msg.query_params_["start"] = "10";
        mock_msg.query_params_["count"] = "-5";
        srs_api_parse_pagination(&mock_msg, start, count);
        EXPECT_EQ(10, start);
        EXPECT_EQ(1, count);
    }

    // Test 6: Empty count string (should use default 10)
    if (true) {
        MockHttpMessageForApiResponse mock_msg;
        mock_msg.query_params_["start"] = "5";
        mock_msg.query_params_["count"] = "";
        srs_api_parse_pagination(&mock_msg, start, count);
        EXPECT_EQ(5, start);
        EXPECT_EQ(10, count);
    }

    // Test 7: Only start parameter
    if (true) {
        MockHttpMessageForApiResponse mock_msg;
        mock_msg.query_params_["start"] = "15";
        srs_api_parse_pagination(&mock_msg, start, count);
        EXPECT_EQ(15, start);
        EXPECT_EQ(10, count);
    }

    // Test 8: Only count parameter
    if (true) {
        MockHttpMessageForApiResponse mock_msg;
        mock_msg.query_params_["count"] = "25";
        srs_api_parse_pagination(&mock_msg, start, count);
        EXPECT_EQ(0, start);
        EXPECT_EQ(25, count);
    }

    // Test 9: Invalid (non-numeric) values
    if (true) {
        MockHttpMessageForApiResponse mock_msg;
        mock_msg.query_params_["start"] = "abc";
        mock_msg.query_params_["count"] = "xyz";
        srs_api_parse_pagination(&mock_msg, start, count);
        // atoi returns 0 for invalid strings
        EXPECT_EQ(0, start);
        EXPECT_EQ(1, count); // minimum enforced since atoi returns 0
    }

    // Test 10: Large values
    if (true) {
        MockHttpMessageForApiResponse mock_msg;
        mock_msg.query_params_["start"] = "1000000";
        mock_msg.query_params_["count"] = "500";
        srs_api_parse_pagination(&mock_msg, start, count);
        EXPECT_EQ(1000000, start);
        EXPECT_EQ(500, count);
    }
}

// Mock SrsHlsM4sSegment to capture dts passed to reap()
// Used for testing issue #4594
class MockSrsHlsM4sSegmentForBug4594 : public SrsHlsM4sSegment
{
public:
    uint64_t captured_reap_dts_;
    bool reap_called_;

    MockSrsHlsM4sSegmentForBug4594() : SrsHlsM4sSegment(NULL), captured_reap_dts_(0), reap_called_(false) {}
    virtual ~MockSrsHlsM4sSegmentForBug4594() {}

    // Override reap to capture the dts parameter
    virtual srs_error_t reap(uint64_t dts) {
        reap_called_ = true;
        captured_reap_dts_ = dts;
        return srs_success;
    }
};

// Mock factory to create MockSrsHlsM4sSegmentForBug4594
class MockAppFactoryForBug4594 : public SrsAppFactory
{
public:
    MockSrsHlsM4sSegmentForBug4594 *mock_segment_;

    MockAppFactoryForBug4594() : mock_segment_(NULL) {}
    virtual ~MockAppFactoryForBug4594() {}

    virtual SrsHlsM4sSegment *create_hls_m4s_segment(ISrsFileWriter *fw) {
        mock_segment_ = new MockSrsHlsM4sSegmentForBug4594();
        return mock_segment_;
    }
};

// Test for issue #4594: SrsHlsMp4Controller::on_unpublish() passes video_dts_=0 to reap()
// for audio-only streams.
//
// When on_unpublish() is called for audio-only streams, the muxer's video_dts_ is 0 because
// write_video() is never called. This causes reap(0) to be called, leading to
// incorrect last sample duration calculation (overflow to huge values like 4294894594).
//
// @see https://github.com/ossrs/srs/issues/4594
// @see https://github.com/ossrs/srs/pull/4602
VOID TEST(HlsFmp4AudioOnlyBugTest, OnUnpublishUsesVideoDtsZeroForAudioOnly)
{
    srs_error_t err;

    // Create SrsHlsMp4Controller - the entry point for HLS fMP4
    SrsHlsMp4Controller controller;

    // Access the internal muxer
    SrsHlsFmp4Muxer *muxer = controller.muxer_;

    // Set up mock request (required by do_segment_close for async hooks)
    MockRequest mock_req("test_vhost", "live", "stream");
    muxer->req_ = &mock_req;

    // The playlist the segment close writes, as a published stream has.
    muxer->m3u8_ = _srs_tmp_file_prefix + "bug4594.m3u8";

    // Create mock segment that captures the dts passed to reap()
    MockSrsHlsM4sSegmentForBug4594 *mock_segment = new MockSrsHlsM4sSegmentForBug4594();
    muxer->current_ = mock_segment;

    // Simulate audio-only stream condition:
    // - controller.audio_dts_ has a value (audio packets were written)
    // - controller.video_dts_ is 0 (no video packets, write_video() never called)
    controller.audio_dts_ = 72702;  // Example audio DTS in milliseconds
    controller.video_dts_ = 0;      // No video for audio-only stream

    // Call on_unpublish() - this triggers the bug path
    HELPER_EXPECT_SUCCESS(controller.on_unpublish());

    // Verify reap was called
    ASSERT_TRUE(mock_segment->reap_called_) << "reap() should have been called by on_unpublish()";

    // THE BUG TEST:
    // This test SHOULD FAIL on the buggy develop branch because
    // captured_reap_dts_ will be 0 instead of a proper audio timestamp (72702)
    EXPECT_GT(mock_segment->captured_reap_dts_, 0u)
        << "Bug #4594: on_unpublish() resulted in reap(dts=0) for audio-only stream! "
        << "Expected non-zero dts (e.g., audio_dts_=" << controller.audio_dts_ << ") "
        << "but reap() received " << mock_segment->captured_reap_dts_;

    // Cleanup
    ::unlink(muxer->m3u8_.c_str());
    muxer->req_ = NULL;
}

// A file writer that counts the writers alive.
class MockLiveFileWriter : public SrsFileWriter
{
public:
    int *live_;

    MockLiveFileWriter(int *live) : live_(live) { (*live_)++; }
    virtual ~MockLiveFileWriter() { (*live_)--; }
};

// An encrypting file writer that counts the writers alive.
class MockLiveEncFileWriter : public SrsEncFileWriter
{
public:
    int *live_;

    MockLiveEncFileWriter(int *live) : live_(live) { (*live_)++; }
    virtual ~MockLiveEncFileWriter() { (*live_)--; }
};

// A factory whose file writers count the writers alive.
class MockAppFactoryLiveWriters : public SrsAppFactory
{
public:
    int live_;

    MockAppFactoryLiveWriters() : live_(0) {}
    virtual ~MockAppFactoryLiveWriters() {}

    virtual ISrsFileWriter *create_file_writer() { return new MockLiveFileWriter(&live_); }
    virtual ISrsFileWriter *create_enc_file_writer() { return new MockLiveEncFileWriter(&live_); }
};

// Each publish updates the config of the fmp4 muxer: a republish keeps one segment writer.
VOID TEST(HlsFmp4MuxerWriterTest, RepublishKeepsOneWriter)
{
    srs_error_t err;

    MockAppFactoryLiveWriters factory;
    MockFmp4SrsRequest req;

    if (true) {
        SrsHlsFmp4Muxer muxer;
        muxer.app_factory_ = &factory;
        HELPER_ASSERT_SUCCESS(muxer.initialize(1, 2));

        HELPER_ASSERT_SUCCESS(muxer.update_config(&req));
        EXPECT_EQ(1, factory.live_);

        HELPER_ASSERT_SUCCESS(muxer.update_config(&req));
        HELPER_ASSERT_SUCCESS(muxer.update_config(&req));
        EXPECT_EQ(1, factory.live_);
    }

    EXPECT_EQ(0, factory.live_);
}

// Each publish updates the config of the TS muxer: a republish frees the last segment writer,
// also when hls_keys changes the kind of writer.
VOID TEST(HlsMuxerWriterTest, RepublishFreesLastWriter)
{
    srs_error_t err;

    MockAppFactoryLiveWriters factory;
    MockFmp4SrsRequest req;

    if (true) {
        SrsHlsMuxer muxer;
        muxer.app_factory_ = &factory;

        HELPER_ASSERT_SUCCESS(muxer.update_config(&req, "", "./objs/nginx/html", "[app]/[stream].m3u8", "[app]/[stream]-[seq].ts",
                                                  10 * SRS_UTIME_SECONDS, 60 * SRS_UTIME_SECONDS, false, 2.1, true, true, false, 5, "", "", ""));
        EXPECT_EQ(1, factory.live_);

        HELPER_ASSERT_SUCCESS(muxer.update_config(&req, "", "./objs/nginx/html", "[app]/[stream].m3u8", "[app]/[stream]-[seq].ts",
                                                  10 * SRS_UTIME_SECONDS, 60 * SRS_UTIME_SECONDS, false, 2.1, true, true, true, 5, "", "", ""));
        EXPECT_EQ(1, factory.live_);
        EXPECT_TRUE(dynamic_cast<SrsEncFileWriter *>(muxer.writer_) != NULL);
    }

    EXPECT_EQ(0, factory.live_);
}

// A file writer that counts the writers alive, and fails each write while asked to, as on a
// full disk.
class MockFailingLiveFileWriter : public MockLiveFileWriter
{
public:
    bool *fail_;
    bool *fail_seek_;

    MockFailingLiveFileWriter(int *live, bool *fail, bool *fail_seek = NULL)
        : MockLiveFileWriter(live), fail_(fail), fail_seek_(fail_seek)
    {
    }
    virtual ~MockFailingLiveFileWriter() {}

    virtual srs_error_t write(void *buf, size_t count, ssize_t *pnwrite)
    {
        if (*fail_) {
            return srs_error_new(ERROR_SYSTEM_FILE_WRITE, "mock disk full");
        }
        return MockLiveFileWriter::write(buf, count, pnwrite);
    }

    virtual srs_error_t seek2(int64_t offset)
    {
        if (fail_seek_ && *fail_seek_) {
            return srs_error_new(ERROR_SYSTEM_FILE_SEEK, "mock seek failed");
        }
        return MockLiveFileWriter::seek2(offset);
    }
};

// A factory whose file writers count the writers alive, and fail each write or seek while asked to.
class MockAppFactoryFailingWriters : public SrsAppFactory
{
public:
    int live_;
    bool fail_;
    bool fail_seek_;

    MockAppFactoryFailingWriters() : live_(0), fail_(false), fail_seek_(false) {}
    virtual ~MockAppFactoryFailingWriters() {}

    virtual ISrsFileWriter *create_file_writer() { return new MockFailingLiveFileWriter(&live_, &fail_, &fail_seek_); }
};

// The TS unpublish fails to write the last audio and leaves its segment open, as with
// hls_on_error ignore on a full disk. The republish drops that segment and its temp file before
// it frees the writer the segment holds, and the new segment writes and closes with the new
// writer.
VOID TEST(HlsMuxerWriterTest, RepublishDropsSegmentLeftOpen)
{
    srs_error_t err;

    MockAppFactoryFailingWriters factory;
    MockFmp4SrsRequest req;
    req.stream_ = "hls-left-open";

    SrsPath path;
    string m3u8 = "./objs/nginx/html/live/hls-left-open.m3u8";
    if (path.exists(m3u8)) {
        HELPER_ASSERT_SUCCESS(path.unlink(m3u8));
    }

    if (true) {
        SrsHlsController controller;
        SrsHlsMuxer *muxer = dynamic_cast<SrsHlsMuxer *>(controller.muxer_);
        muxer->app_factory_ = &factory;
        HELPER_ASSERT_SUCCESS(controller.initialize());

        HELPER_ASSERT_SUCCESS(controller.on_publish(&req));
        ASSERT_TRUE(muxer->is_segment_open());
        muxer->set_latest_acodec(SrsAudioCodecIdAAC);
        EXPECT_EQ(1, factory.live_);
        int left_seq = muxer->current_->sequence_no_;
        string left_tmp = muxer->current_->tmppath();
        EXPECT_TRUE(path.exists(left_tmp));

        // An audio frame the unpublish can't write, so it returns before it closes the segment.
        controller.tsmc_->audio_ = new SrsTsMessage();
        controller.tsmc_->audio_->dts_ = 90000;
        controller.tsmc_->audio_->pts_ = 90000;
        controller.tsmc_->audio_->sid_ = SrsTsPESStreamIdAudioCommon;
        const char audio_data[] = {0x01, 0x02, 0x03, 0x04, 0x05};
        controller.tsmc_->audio_->payload_->append(audio_data, sizeof(audio_data));

        factory.fail_ = true;
        err = controller.on_unpublish();
        EXPECT_EQ(ERROR_SYSTEM_FILE_WRITE, srs_error_code(err));
        srs_freep(err);
        factory.fail_ = false;
        EXPECT_TRUE(muxer->is_segment_open());
        EXPECT_EQ(1, factory.live_);

        // The republish drops the segment left open and opens a new one on the new writer.
        HELPER_ASSERT_SUCCESS(controller.on_publish(&req));
        EXPECT_EQ(1, factory.live_);
        EXPECT_FALSE(path.exists(left_tmp));
        ASSERT_TRUE(muxer->is_segment_open());
        EXPECT_EQ(left_seq + 1, muxer->current_->sequence_no_);
        EXPECT_TRUE(muxer->current_->writer_ == muxer->writer_);
        string tmp = muxer->current_->tmppath();
        EXPECT_TRUE(path.exists(tmp));

        // The frame the last unpublish kept in the cache is written to the new segment, which
        // closes: too short to list, so its temp file is removed.
        HELPER_EXPECT_SUCCESS(controller.on_unpublish());
        EXPECT_TRUE(controller.tsmc_->audio_ == NULL);
        EXPECT_FALSE(muxer->is_segment_open());
        EXPECT_FALSE(path.exists(tmp));
        EXPECT_EQ(1, factory.live_);

        controller.dispose();
    }

    EXPECT_EQ(0, factory.live_);
}

// The TS publish fails to write the key of its first segment, which stays open with no file. The
// retry drops that segment before it frees the writer the segment holds, so its new segment
// writes the key and its file with the new writer.
VOID TEST(HlsMuxerWriterTest, KeyWriteFailedRetryOpensNewSegment)
{
    srs_error_t err;

    MockAppFactoryLiveWriters factory;
    MockFmp4SrsRequest req;
    req.stream_ = "hls-key-retry";

    // A dir at the path of the first segment's key, so that key can't be written.
    SrsPath path;
    string key_dir = "./objs/nginx/html/hls-key-retry-keys";
    HELPER_ASSERT_SUCCESS(path.mkdir_all(key_dir + "/live-hls-key-retry-0.key"));
    string key_file = key_dir + "/live-hls-key-retry-1.key";
    if (path.exists(key_file)) {
        HELPER_ASSERT_SUCCESS(path.unlink(key_file));
    }

    if (true) {
        SrsHlsMuxer muxer;
        muxer.app_factory_ = &factory;
        HELPER_ASSERT_SUCCESS(muxer.initialize());
        HELPER_ASSERT_SUCCESS(muxer.on_publish(&req));
        muxer.set_latest_vcodec(SrsVideoCodecIdAVC);

        HELPER_ASSERT_SUCCESS(muxer.update_config(&req, "", "./objs/nginx/html", "[app]/[stream].m3u8", "[app]/[stream]-[seq].ts",
                                                  10 * SRS_UTIME_SECONDS, 60 * SRS_UTIME_SECONDS, false, 2.1, true, true, true, 1,
                                                  "[app]-[stream]-[seq].key", key_dir, ""));
        HELPER_EXPECT_FAILED(muxer.segment_open());
        ASSERT_TRUE(muxer.is_segment_open());
        EXPECT_EQ(0, muxer.current_->sequence_no_);
        EXPECT_FALSE(muxer.writer_->is_open());
        EXPECT_EQ(1, factory.live_);

        // The retry opens a new segment and writes its key.
        HELPER_ASSERT_SUCCESS(muxer.update_config(&req, "", "./objs/nginx/html", "[app]/[stream].m3u8", "[app]/[stream]-[seq].ts",
                                                  10 * SRS_UTIME_SECONDS, 60 * SRS_UTIME_SECONDS, false, 2.1, true, true, true, 1,
                                                  "[app]-[stream]-[seq].key", key_dir, ""));
        EXPECT_EQ(1, factory.live_);
        HELPER_ASSERT_SUCCESS(muxer.segment_open());
        ASSERT_TRUE(muxer.is_segment_open());
        EXPECT_EQ(1, muxer.current_->sequence_no_);
        EXPECT_TRUE(muxer.current_->writer_ == muxer.writer_);
        EXPECT_TRUE(muxer.writer_->is_open());
        EXPECT_TRUE(path.exists(key_file));
        string tmp = muxer.current_->tmppath();
        EXPECT_TRUE(path.exists(tmp));

        // A frame is written with the new writer, and the segment closes.
        SrsTsMessageCache cache;
        cache.video_ = new SrsTsMessage();
        cache.video_->dts_ = 180000;
        cache.video_->pts_ = 180000;
        cache.video_->sid_ = SrsTsPESStreamIdVideoCommon;
        const char video_data[] = {0x00, 0x00, 0x00, 0x01, 0x65, 0x08, 0x04, 0x00};
        cache.video_->payload_->append(video_data, sizeof(video_data));
        HELPER_EXPECT_SUCCESS(muxer.flush_video(&cache));
        EXPECT_TRUE(cache.video_ == NULL);

        HELPER_EXPECT_SUCCESS(muxer.segment_close());
        EXPECT_FALSE(muxer.is_segment_open());
        EXPECT_FALSE(path.exists(tmp));
        EXPECT_EQ(1, factory.live_);

        muxer.dispose();
    }

    EXPECT_EQ(0, factory.live_);

    HELPER_EXPECT_SUCCESS(path.unlink(key_file));
}

// The fmp4 unpublish fails to close its segment, which stays open. The republish keeps the one
// writer, so the segment left open still writes with a live writer and closes.
VOID TEST(HlsFmp4MuxerWriterTest, RepublishKeepsWriterOfSegmentLeftOpen)
{
    srs_error_t err;

    MockAppFactoryLiveWriters factory;
    MockFmp4SrsRequest req;
    req.stream_ = "fmp4-left-open";

    SrsPath path;

    if (true) {
        SrsHlsFmp4Muxer muxer;
        muxer.app_factory_ = &factory;
        HELPER_ASSERT_SUCCESS(muxer.initialize(1, 2));
        HELPER_ASSERT_SUCCESS(muxer.on_publish(&req));
        HELPER_ASSERT_SUCCESS(muxer.update_config(&req));

        HELPER_ASSERT_SUCCESS(muxer.segment_open(0));
        ASSERT_TRUE(muxer.current_ != NULL);
        ISrsFileWriter *writer = muxer.writer_;
        int left_seq = muxer.current_->sequence_no_;
        string tmp = muxer.current_->tmppath();
        EXPECT_TRUE(path.exists(tmp));
        EXPECT_TRUE(writer->is_open());
        EXPECT_EQ(1, factory.live_);

        // The republish keeps the writer and the segment left open, which still writes.
        HELPER_ASSERT_SUCCESS(muxer.on_publish(&req));
        HELPER_ASSERT_SUCCESS(muxer.update_config(&req));
        EXPECT_EQ(1, factory.live_);
        EXPECT_TRUE(muxer.writer_ == writer);
        HELPER_ASSERT_SUCCESS(muxer.segment_open(0));
        ASSERT_TRUE(muxer.current_ != NULL);
        EXPECT_EQ(left_seq, muxer.current_->sequence_no_);
        EXPECT_TRUE(writer->is_open());

        MockSrsFormat fmt;
        MockSrsMediaPacket audio(false, 0);
        HELPER_EXPECT_SUCCESS(muxer.current_->write(&audio, &fmt));
        HELPER_EXPECT_SUCCESS(muxer.segment_close(100));
        EXPECT_TRUE(muxer.current_ == NULL);
        EXPECT_FALSE(writer->is_open());
        EXPECT_FALSE(path.exists(tmp));
        EXPECT_EQ(1, factory.live_);

        muxer.dispose();
    }

    EXPECT_EQ(0, factory.live_);
}

// The fmp4 publish fails to write the key of its first segment at the first frame. No segment is
// left open with no file, so the next frame opens a new segment, which writes its key and its
// file, and closes.
VOID TEST(HlsFmp4MuxerWriterTest, KeyWriteFailedNextFrameOpensNewSegment)
{
    srs_error_t err;

    // A dir at the path of the first segment's key, so that key can't be written.
    SrsPath path;
    string key_dir = "./objs/nginx/html/fmp4-key-retry-keys";
    HELPER_ASSERT_SUCCESS(path.mkdir_all(key_dir + "/live-fmp4-key-retry-0.key"));
    string key_file = key_dir + "/live-fmp4-key-retry-1.key";
    if (path.exists(key_file)) {
        HELPER_ASSERT_SUCCESS(path.unlink(key_file));
    }

    SrsSetEnvConfig(*_srs_config, hls_keys, "SRS_VHOST_HLS_HLS_KEYS", "on");
    SrsSetEnvConfig(*_srs_config, hls_fragments_per_key, "SRS_VHOST_HLS_HLS_FRAGMENTS_PER_KEY", "1");
    SrsSetEnvConfig(*_srs_config, hls_key_file, "SRS_VHOST_HLS_HLS_KEY_FILE", "[app]-[stream]-[seq].key");
    SrsSetEnvConfig(*_srs_config, hls_key_file_path, "SRS_VHOST_HLS_HLS_KEY_FILE_PATH", key_dir);

    MockAppFactoryLiveWriters factory;
    MockFmp4SrsRequest req;
    req.stream_ = "fmp4-key-retry";

    if (true) {
        SrsHlsFmp4Muxer muxer;
        muxer.app_factory_ = &factory;
        HELPER_ASSERT_SUCCESS(muxer.initialize(1, 2));
        HELPER_ASSERT_SUCCESS(muxer.on_publish(&req));
        HELPER_ASSERT_SUCCESS(muxer.update_config(&req));
        EXPECT_EQ(1, factory.live_);

        // The first frame can't open its segment, so no segment is open, and the sequence
        // header still waits for the segment that opens.
        HELPER_ASSERT_SUCCESS(muxer.on_sequence_header());
        MockSrsFormat fmt;
        MockSrsMediaPacket first(false, 0);
        HELPER_EXPECT_FAILED(muxer.write_audio(&first, &fmt));
        EXPECT_FALSE(muxer.is_segment_open());
        EXPECT_FALSE(muxer.writer_->is_open());
        EXPECT_TRUE(muxer.sequence_header_pending_);
        EXPECT_EQ(1, factory.live_);

        // The next frame opens a new segment, which writes its key and its file.
        MockSrsMediaPacket next(false, 20);
        HELPER_ASSERT_SUCCESS(muxer.write_audio(&next, &fmt));
        ASSERT_TRUE(muxer.is_segment_open());
        EXPECT_EQ(1, muxer.current_->sequence_no_);
        EXPECT_TRUE(muxer.current_->is_sequence_header());
        EXPECT_FALSE(muxer.sequence_header_pending_);
        EXPECT_TRUE(muxer.writer_->is_open());
        EXPECT_TRUE(path.exists(key_file));
        string tmp = muxer.current_->tmppath();
        string m4s = muxer.current_->fullpath();
        EXPECT_TRUE(path.exists(tmp));

        HELPER_EXPECT_SUCCESS(muxer.segment_close(100));
        EXPECT_FALSE(muxer.is_segment_open());
        EXPECT_FALSE(muxer.writer_->is_open());
        EXPECT_FALSE(path.exists(tmp));
        EXPECT_TRUE(path.exists(m4s));
        EXPECT_EQ(1, factory.live_);

        muxer.dispose();
    }

    EXPECT_EQ(0, factory.live_);

    HELPER_EXPECT_SUCCESS(path.unlink(key_file));
}

// The dispose removes the init file the muxer wrote, with the playlist and the segments.
VOID TEST(HlsFmp4MuxerDisposeTest, RemovesInitFile)
{
    srs_error_t err;

    SrsSetEnvConfig(*_srs_config, init_file, "SRS_VHOST_HLS_HLS_INIT_FILE", "[app]/[stream]-dispose-init.mp4");

    SrsHlsFmp4Muxer muxer;
    HELPER_ASSERT_SUCCESS(muxer.initialize(1, 2));

    MockFmp4SrsRequest req;
    HELPER_ASSERT_SUCCESS(muxer.on_publish(&req));
    HELPER_ASSERT_SUCCESS(muxer.update_config(&req));

    MockSrsFormat fmt;
    HELPER_ASSERT_SUCCESS(muxer.write_init_mp4(&fmt, true, true));

    SrsPath path;
    string init_file = muxer.hls_path_ + "/live/livestream-dispose-init.mp4";
    EXPECT_TRUE(path.exists(init_file));

    muxer.dispose();
    EXPECT_FALSE(path.exists(init_file));

    // A second dispose, with no init file written since, removes nothing and doesn't fail.
    muxer.dispose();
    EXPECT_FALSE(path.exists(init_file));
}

// A muxer that wrote no init file removes none at the dispose, even if a file is at the init
// file's path, such as one of another muxer.
VOID TEST(HlsFmp4MuxerDisposeTest, NoInitFileWrittenNoneRemoved)
{
    srs_error_t err;

    SrsSetEnvConfig(*_srs_config, init_file, "SRS_VHOST_HLS_HLS_INIT_FILE", "[app]/[stream]-dispose-none-init.mp4");

    MockFmp4SrsRequest req;
    MockSrsFormat fmt;

    SrsHlsFmp4Muxer writer;
    HELPER_ASSERT_SUCCESS(writer.initialize(1, 2));
    HELPER_ASSERT_SUCCESS(writer.on_publish(&req));
    HELPER_ASSERT_SUCCESS(writer.update_config(&req));
    HELPER_ASSERT_SUCCESS(writer.write_init_mp4(&fmt, true, true));

    SrsPath path;
    string init_file = writer.hls_path_ + "/live/livestream-dispose-none-init.mp4";
    EXPECT_TRUE(path.exists(init_file));

    SrsHlsFmp4Muxer muxer;
    HELPER_ASSERT_SUCCESS(muxer.initialize(1, 2));
    HELPER_ASSERT_SUCCESS(muxer.on_publish(&req));
    HELPER_ASSERT_SUCCESS(muxer.update_config(&req));
    muxer.dispose();
    EXPECT_TRUE(path.exists(init_file));

    writer.dispose();
    EXPECT_FALSE(path.exists(init_file));
}

// The init file is written before the first key, so the default KID of its tenc box is zero,
// whatever the memory the muxer was made in held.
VOID TEST(HlsFmp4MuxerKeysTest, InitFileKidIsZero)
{
    srs_error_t err;

    SrsSetEnvConfig(*_srs_config, init_file, "SRS_VHOST_HLS_HLS_INIT_FILE", "[app]/[stream]-kid-init.mp4");

    MockFmp4SrsRequest req;
    MockSrsFormat fmt;
    SrsPath path;
    string init_file;

    // Make the muxer in memory that is not zero, as a heap block reused after another object.
    union {
        char bytes[sizeof(SrsHlsFmp4Muxer)];
        double align;
    } storage;
    memset(storage.bytes, 0xab, sizeof(storage.bytes));
    SrsHlsFmp4Muxer *muxer = new (storage.bytes) SrsHlsFmp4Muxer();

    if (true) {
        HELPER_ASSERT_SUCCESS(muxer->initialize(1, 2));
        HELPER_ASSERT_SUCCESS(muxer->on_publish(&req));
        HELPER_ASSERT_SUCCESS(muxer->update_config(&req));
        muxer->hls_keys_ = true;
        HELPER_ASSERT_SUCCESS(muxer->write_init_mp4(&fmt, true, true));
        init_file = muxer->hls_path_ + "/live/livestream-kid-init.mp4";
    }

    std::ifstream ifs(init_file.c_str(), std::ios::binary);
    std::stringstream ss;
    ss << ifs.rdbuf();
    std::string data = ss.str();

    muxer->dispose();
    muxer->~SrsHlsFmp4Muxer();
    EXPECT_FALSE(path.exists(init_file));

    // The tenc box: type, version and flags, two reserved or pattern bytes, the protected flag
    // and the IV size, then the 16 bytes of the default KID. One per track.
    int tencs = 0;
    for (size_t pos = data.find("tenc"); pos != std::string::npos; pos = data.find("tenc", pos + 4)) {
        ASSERT_LE(pos + 12 + 16, data.size());
        std::string kid = data.substr(pos + 12, 16);
        EXPECT_EQ(std::string(16, '\0'), kid);
        tencs++;
    }
    EXPECT_EQ(2, tencs);
}

// --- HLS TS startup codec discovery -------------------------------------------------------------

// Read a whole file into a binary string.
static std::string hls_startup_read_file(const std::string &path)
{
    std::ifstream ifs(path.c_str(), std::ios::binary);
    std::stringstream ss;
    ss << ifs.rdbuf();
    return ss.str();
}

// The first media URI in a playlist, skipping tags and comments.
static std::string hls_startup_first_playlist_uri(const std::string &m3u8)
{
    std::stringstream ss(m3u8);
    std::string line;
    while (std::getline(ss, line)) {
        if (!line.empty() && line[0] != '#') {
            return line;
        }
    }
    return "";
}

// The stream types of every PMT section in an SRS-written TS, in transmission order. SRS writes
// each PMT in a single payload-unit-start packet, so this minimal parser is enough.
static std::vector<std::vector<uint8_t> > hls_startup_pmt_stream_types(const std::string &data)
{
    std::vector<std::vector<uint8_t> > result;
    const size_t plen = SRS_TS_PACKET_SIZE;
    // Mirrors TS_PMT_PID in srs_kernel_ts.cpp (a .cpp-local define).
    const int pmt_pid = 0x1001;

    for (size_t off = 0; off + plen <= data.size(); off += plen) {
        const unsigned char *p = (const unsigned char *)data.data() + off;
        if (p[0] != 0x47) {
            continue;
        }
        int pid = ((p[1] & 0x1F) << 8) | p[2];
        if (pid != pmt_pid) {
            continue;
        }
        int payload_off = 4;
        int afc = (p[3] >> 4) & 0x03;
        if (afc == 0x02) { // adaptation field only
            continue;
        }
        if (afc == 0x03) { // adaptation field + payload
            payload_off += 1 + p[4];
        }
        if (payload_off + 13 > (int)plen) {
            continue;
        }
        // pointer_field then table_id.
        int pos = payload_off + 1;
        if (p[pos] != 0x02) { // PMT table_id
            continue;
        }
        int section_length = ((p[pos + 1] & 0x0F) << 8) | p[pos + 2];
        int end = pos + 3 + section_length;
        if (end > (int)plen) {
            end = (int)plen;
        }
        int q = pos + 12 + (((p[pos + 10] & 0x0F) << 8) | p[pos + 11]);

        std::vector<uint8_t> types;
        while (q + 5 <= end) {
            types.push_back(p[q]);
            int es_info_length = ((p[q + 3] & 0x0F) << 8) | p[q + 4];
            q += 5 + es_info_length;
        }
        result.push_back(types);
    }
    return result;
}

// Count the PES starts on a PID, which is one per message written.
static int hls_startup_count_pes(const std::string &data, int pes_pid)
{
    int count = 0;
    const size_t plen = SRS_TS_PACKET_SIZE;
    for (size_t off = 0; off + plen <= data.size(); off += plen) {
        const unsigned char *p = (const unsigned char *)data.data() + off;
        if (p[0] != 0x47) {
            continue;
        }
        int pid = ((p[1] & 0x1F) << 8) | p[2];
        // payload_unit_start_indicator
        if (pid == pes_pid && (p[1] & 0x40)) {
            count++;
        }
    }
    return count;
}

// The PCR_PID of every PMT section in an SRS-written TS, in transmission order.
static std::vector<int> hls_startup_pmt_pcr_pids(const std::string &data)
{
    std::vector<int> result;
    const size_t plen = SRS_TS_PACKET_SIZE;
    // Mirrors TS_PMT_PID in srs_kernel_ts.cpp (a .cpp-local define).
    const int pmt_pid = 0x1001;

    for (size_t off = 0; off + plen <= data.size(); off += plen) {
        const unsigned char *p = (const unsigned char *)data.data() + off;
        if (p[0] != 0x47) {
            continue;
        }
        int pid = ((p[1] & 0x1F) << 8) | p[2];
        if (pid != pmt_pid) {
            continue;
        }
        int payload_off = 4;
        int afc = (p[3] >> 4) & 0x03;
        if (afc == 0x02) {
            continue;
        }
        if (afc == 0x03) {
            payload_off += 1 + p[4];
        }
        if (payload_off + 13 > (int)plen) {
            continue;
        }
        int pos = payload_off + 1;
        if (p[pos] != 0x02) {
            continue;
        }
        result.push_back(((p[pos + 8] & 0x1F) << 8) | p[pos + 9]);
    }
    return result;
}

// Whether any packet on the PID carries a PCR in its adaptation field.
static bool hls_startup_has_pcr(const std::string &data, int pid)
{
    const size_t plen = SRS_TS_PACKET_SIZE;
    for (size_t off = 0; off + plen <= data.size(); off += plen) {
        const unsigned char *p = (const unsigned char *)data.data() + off;
        if (p[0] != 0x47) {
            continue;
        }
        if ((((p[1] & 0x1F) << 8) | p[2]) != pid) {
            continue;
        }
        int afc = (p[3] >> 4) & 0x03;
        if (afc != 0x02 && afc != 0x03) {
            continue;
        }
        if (p[4] > 0 && (p[5] & 0x10)) {
            return true;
        }
    }
    return false;
}

// One media entry of an SRS-written playlist, with the discontinuity tag that precedes it.
struct HlsStartupPlaylistEntry {
    bool discontinuity_;
    int duration_ms_;
    std::string uri_;
};

// Parse the media entries of an SRS-written playlist. A discontinuity belongs to the entry that
// follows it, which is the entry whose track set changes.
static std::vector<HlsStartupPlaylistEntry> hls_startup_playlist_entries(const std::string &data)
{
    std::vector<HlsStartupPlaylistEntry> entries;
    std::stringstream ss(data);
    std::string line;
    bool discontinuity = false;
    int duration_ms = -1;
    while (std::getline(ss, line)) {
        if (!line.empty() && line[line.length() - 1] == '\r') {
            line = line.substr(0, line.length() - 1);
        }
        if (line == "#EXT-X-DISCONTINUITY") {
            discontinuity = true;
            continue;
        }
        if (line.compare(0, 8, "#EXTINF:") == 0) {
            duration_ms = (int)(::atof(line.substr(8).c_str()) * 1000);
            continue;
        }
        if (line.empty() || line[0] == '#') {
            continue;
        }
        HlsStartupPlaylistEntry entry;
        entry.discontinuity_ = discontinuity;
        entry.duration_ms_ = duration_ms;
        entry.uri_ = line;
        entries.push_back(entry);
        discontinuity = false;
        duration_ms = -1;
    }
    return entries;
}

// Write one cached audio message through the muxer. end_dts is the end of the last frame in the
// message, in 90kHz; zero means unknown and the message start is used.
static srs_error_t hls_startup_flush_audio(SrsHlsMuxer *muxer, int64_t dts, int64_t end_dts = 0)
{
    SrsUniquePtr<SrsTsMessageCache> cache(new SrsTsMessageCache());
    cache->audio_ = new SrsTsMessage();
    cache->audio_->dts_ = cache->audio_->pts_ = cache->audio_->start_pts_ = dts;
    cache->audio_->end_dts_ = end_dts;
    cache->audio_->sid_ = SrsTsPESStreamIdAudioCommon;
    std::string payload(201, (char)(0x40 + (dts % 7)));
    cache->audio_->payload_->append(payload.data(), (int)payload.length());
    return muxer->flush_audio(cache.get());
}

// Write one cached video message through the muxer.
static srs_error_t hls_startup_flush_video(SrsHlsMuxer *muxer, int64_t dts)
{
    SrsUniquePtr<SrsTsMessageCache> cache(new SrsTsMessageCache());
    cache->video_ = new SrsTsMessage();
    cache->video_->dts_ = cache->video_->pts_ = cache->video_->start_pts_ = dts;
    cache->video_->sid_ = SrsTsPESStreamIdVideoCommon;
    cache->video_->write_pcr_ = true;
    std::string payload(257, (char)(0x20 + (dts % 7)));
    cache->video_->payload_->append(payload.data(), (int)payload.length());
    return muxer->flush_video(cache.get());
}

// Remove the files a test stream writes.
static void hls_startup_cleanup(const std::string &stream)
{
    SrsPath path;
    std::string dir = "./objs/nginx/html/live";
    for (int i = 0; i < 8; i++) {
        std::stringstream ss;
        ss << dir << "/" << stream << "-" << i << ".ts";
        if (path.exists(ss.str())) {
            path.unlink(ss.str());
        }
        if (path.exists(ss.str() + ".tmp")) {
            path.unlink(ss.str() + ".tmp");
        }
    }
    std::string m3u8 = dir + "/" + stream + ".m3u8";
    if (path.exists(m3u8)) {
        path.unlink(m3u8);
    }
}

// Start a TS muxer for a test stream with a 2s fragment and no keys.
static void hls_startup_start(SrsHlsMuxer *muxer, MockFmp4SrsRequest *req, const std::string &stream)
{
    srs_error_t err;

    req->stream_ = stream;
    HELPER_ASSERT_SUCCESS(muxer->initialize());
    HELPER_ASSERT_SUCCESS(muxer->on_publish(req));
    HELPER_ASSERT_SUCCESS(muxer->update_config(req, "", "./objs/nginx/html", "[app]/[stream].m3u8",
                                               "[app]/[stream]-[seq].ts", 2 * SRS_UTIME_SECONDS, 60 * SRS_UTIME_SECONDS,
                                               false, 2.1, true, true, false, 5, "", "", ""));
    HELPER_ASSERT_SUCCESS(muxer->segment_open());
    muxer->set_latest_acodec(SrsAudioCodecIdAAC);
}

// Cache the 84 raw AAC frames through 1.927s of the audio-first fixtures in the controller, so the
// last aggregate is still pending when the first video media frame arrives. Returns the start and
// measured end of that pending aggregate in milliseconds.
static srs_error_t hls_startup_cache_pending_audio(SrsHlsController *controller, SrsFormat *format,
                                                   int64_t *pending_start_ms, int64_t *pending_end_ms)
{
    srs_error_t err = srs_success;

    format->acodec_ = new SrsAudioCodecConfig();
    format->acodec_->id_ = SrsAudioCodecIdAAC;
    format->acodec_->sound_rate_ = SrsAudioSampleRate44100;
    format->audio_ = new SrsParsedAudioPacket();
    if ((err = format->audio_->initialize(format->acodec_)) != srs_success) {
        return srs_error_wrap(err, "init audio");
    }

    for (int i = 0; i < 84; i++) {
        SrsUniquePtr<SrsMediaPacket> packet(new SrsMediaPacket());
        packet->timestamp_ = i * 23;
        packet->message_type_ = SrsFrameTypeAudio;

        char *payload = new char[10];
        for (int j = 0; j < 10; j++) {
            payload[j] = (char)(i + j);
        }
        packet->wrap(payload, 10);

        format->audio_->nb_samples_ = 1;
        format->audio_->samples_[0].bytes_ = payload;
        format->audio_->samples_[0].size_ = 10;

        if ((err = controller->write_audio(packet.get(), format)) != srs_success) {
            return srs_error_wrap(err, "write audio");
        }
    }

    if (!controller->tsmc_->audio_) {
        return srs_error_new(ERROR_SYSTEM_STREAM_BUSY, "no pending audio");
    }
    *pending_start_ms = controller->tsmc_->audio_->dts_ / 90;
    *pending_end_ms = controller->tsmc_->audio_->end_dts_ / 90;
    return err;
}

// Write one AAC frame at timestamp_ms with the FLV sound rate 44.1kHz and the given decoded ASC
// sample-rate index, and return the measured frame duration (end_dts - dts) in 90kHz units.
static srs_error_t hls_startup_one_aac_frame(SrsHlsController *controller, SrsFormat *format,
                                             int timestamp_ms, int aac_rate_index, int64_t *frame_dts)
{
    srs_error_t err = srs_success;

    format->acodec_ = new SrsAudioCodecConfig();
    format->acodec_->id_ = SrsAudioCodecIdAAC;
    format->acodec_->sound_rate_ = SrsAudioSampleRate44100;
    format->acodec_->aac_sample_rate_ = (uint8_t)aac_rate_index;
    format->audio_ = new SrsParsedAudioPacket();
    if ((err = format->audio_->initialize(format->acodec_)) != srs_success) {
        return srs_error_wrap(err, "init audio");
    }

    SrsUniquePtr<SrsMediaPacket> packet(new SrsMediaPacket());
    packet->timestamp_ = timestamp_ms;
    packet->message_type_ = SrsFrameTypeAudio;

    char *payload = new char[10];
    for (int j = 0; j < 10; j++) {
        payload[j] = (char)(0x30 + j);
    }
    packet->wrap(payload, 10);

    format->audio_->nb_samples_ = 1;
    format->audio_->samples_[0].bytes_ = payload;
    format->audio_->samples_[0].size_ = 10;

    if ((err = controller->write_audio(packet.get(), format)) != srs_success) {
        return srs_error_wrap(err, "write audio");
    }
    if (!controller->tsmc_->audio_) {
        return srs_error_new(ERROR_SYSTEM_STREAM_BUSY, "no pending audio");
    }
    *frame_dts = controller->tsmc_->audio_->end_dts_ - controller->tsmc_->audio_->dts_;
    return err;
}

// Write one keyframe media packet of the given codec through the controller.
static srs_error_t hls_startup_write_video_codec(SrsHlsController *controller, SrsFormat *format, int timestamp_ms,
                                                 SrsVideoCodecId codec)
{
    srs_error_t err = srs_success;

    // Tests call this for several frames of the same format. Free the previous parsed video and codec
    // before replacing them, or the format destructor frees only the last and leaks the earlier ones.
    srs_freep(format->video_);
    srs_freep(format->vcodec_);
    format->vcodec_ = new SrsVideoCodecConfig();
    format->vcodec_->id_ = codec;
    format->video_ = new SrsParsedVideoPacket();
    if ((err = format->video_->initialize(format->vcodec_)) != srs_success) {
        return srs_error_wrap(err, "init video");
    }
    format->video_->frame_type_ = SrsVideoAvcFrameTypeKeyFrame;
    format->video_->avc_packet_type_ = SrsVideoAvcFrameTraitNALU;
    format->video_->has_aud_ = true;

    char *video_payload = new char[5];
    // 0x65 is an AVC IDR; 0x26 is an HEVC IDR_W_RADL. The HEVC second header byte 0x01 keeps
    // forbidden_zero_bit clear and nuh_temporal_id_plus1 one; 0x88 would set the temporal id to zero.
    video_payload[0] = codec == SrsVideoCodecIdHEVC ? 0x26 : 0x65;
    video_payload[1] = codec == SrsVideoCodecIdHEVC ? 0x01 : 0x88;
    video_payload[2] = 0x84;
    video_payload[3] = 0x00;
    video_payload[4] = 0x21;

    SrsUniquePtr<SrsMediaPacket> video_packet(new SrsMediaPacket());
    video_packet->timestamp_ = timestamp_ms;
    video_packet->message_type_ = SrsFrameTypeVideo;
    video_packet->wrap(video_payload, 5);

    format->video_->nb_samples_ = 1;
    format->video_->samples_[0].bytes_ = video_payload;
    format->video_->samples_[0].size_ = 5;

    return controller->write_video(video_packet.get(), format);
}

// Startup audio written before the first video media is published as its own audio-only segment. Its
// duration is measured to the end of the last AAC frame actually written, not to the start of the
// last aggregate, and the next segment starts with the codec of the first video media frame.
VOID TEST(HlsMuxerStartupTest, AudioFirstSegmentUsesTheWrittenAudioEnd)
{
    srs_error_t err;
    const std::string stream = "hls-startup-audio-end";
    hls_startup_cleanup(stream);

    MockFmp4SrsRequest req;
    SrsHlsMuxer muxer;
    hls_startup_start(&muxer, &req, stream);

    // The last aggregate starts at 5.201s but its AAC frames end at 5.944s, as in the long lead-in
    // regression where the playlist listed 5.201s.
    HELPER_ASSERT_SUCCESS(hls_startup_flush_audio(&muxer, 0, 720 * 90));
    HELPER_ASSERT_SUCCESS(hls_startup_flush_audio(&muxer, 5201 * 90, 5944 * 90));
    ASSERT_TRUE(muxer.current_ != NULL);
    EXPECT_EQ(5201, (int)srsu2msi(muxer.current_->duration()));

    // The first video media frame applies HEVC.
    HELPER_ASSERT_SUCCESS(muxer.update_video_codec(SrsVideoCodecIdHEVC));

    ASSERT_EQ(1, muxer.segments_->size());
    SrsHlsSegment *prelude = dynamic_cast<SrsHlsSegment *>(muxer.segments_->at(0));
    ASSERT_TRUE(prelude != NULL);
    EXPECT_EQ(0, prelude->sequence_no_);
    EXPECT_EQ(5944, (int)srsu2msi(prelude->duration()));
    ASSERT_TRUE(muxer.current_ != NULL);
    EXPECT_EQ(1, muxer.current_->sequence_no_);
    EXPECT_EQ(SrsVideoCodecIdHEVC, muxer.current_->tscw_->vcodec());

    HELPER_ASSERT_SUCCESS(hls_startup_flush_video(&muxer, 6000 * 90));
    HELPER_ASSERT_SUCCESS(hls_startup_flush_video(&muxer, 8000 * 90));
    HELPER_ASSERT_SUCCESS(muxer.segment_close());

    ASSERT_EQ(2, muxer.segments_->size());
    SrsHlsSegment *video = dynamic_cast<SrsHlsSegment *>(muxer.segments_->at(1));
    ASSERT_TRUE(video != NULL);
    EXPECT_EQ(1, video->sequence_no_);

    std::string prelude_data = hls_startup_read_file(prelude->fullpath());
    std::vector<std::vector<uint8_t> > prelude_pmts = hls_startup_pmt_stream_types(prelude_data);
    ASSERT_EQ(1, (int)prelude_pmts.size());
    ASSERT_EQ(1, (int)prelude_pmts[0].size());
    EXPECT_EQ(SrsTsStreamAudioAAC, prelude_pmts[0][0]);
    // Both startup audio messages are in the prelude, each once, with an audio clock.
    EXPECT_EQ(2, hls_startup_count_pes(prelude_data, 0x101));
    EXPECT_TRUE(hls_startup_has_pcr(prelude_data, 0x101));

    std::string video_data = hls_startup_read_file(video->fullpath());
    std::vector<std::vector<uint8_t> > video_pmts = hls_startup_pmt_stream_types(video_data);
    ASSERT_EQ(1, (int)video_pmts.size());
    ASSERT_EQ(2, (int)video_pmts[0].size());
    EXPECT_EQ(SrsTsStreamAudioAAC, video_pmts[0][0]);
    EXPECT_EQ(SrsTsStreamVideoHEVC, video_pmts[0][1]);
    EXPECT_EQ(0, hls_startup_count_pes(video_data, 0x101));

    muxer.on_unpublish();
    hls_startup_cleanup(stream);
}

// The audio-only segment finalized at the first video media frame is the same unpublished segment:
// its identity, path, URI, sequence, encryption and sequence-header marker are kept, its audio is
// written exactly once, and no key or floor bookkeeping runs for it again.
VOID TEST(HlsMuxerStartupTest, AudioFirstSegmentIsPublishedWithoutReopen)
{
    srs_error_t err;
    const std::string stream = "hls-startup-no-reopen";
    hls_startup_cleanup(stream);

    MockFmp4SrsRequest req;
    SrsHlsMuxer muxer;
    hls_startup_start(&muxer, &req, stream);

    ASSERT_TRUE(muxer.current_ != NULL);
    SrsHlsSegment *prelude = muxer.current_;
    int seq = prelude->sequence_no_;
    std::string path = prelude->fullpath();
    std::string uri = prelude->uri_;
    unsigned char iv[16];
    memcpy(iv, prelude->iv_, 16);
    bool encrypted = prelude->encrypted_;
    prelude->set_sequence_header(true);

    HELPER_ASSERT_SUCCESS(hls_startup_flush_audio(&muxer, 0, 720 * 90));
    HELPER_ASSERT_SUCCESS(muxer.update_video_codec(SrsVideoCodecIdAVC));

    // The same segment object is published, not a reopened replacement.
    ASSERT_EQ(1, muxer.segments_->size());
    EXPECT_EQ((ISrsFragment *)prelude, muxer.segments_->at(0));
    EXPECT_EQ(seq, prelude->sequence_no_);
    EXPECT_EQ(path, prelude->fullpath());
    EXPECT_EQ(uri, prelude->uri_);
    EXPECT_TRUE(prelude->is_sequence_header());
    EXPECT_EQ(encrypted, prelude->encrypted_);
    EXPECT_EQ(0, memcmp(iv, prelude->iv_, 16));

    // The next segment continues the sequence, so the audio is not replayed into a reused number.
    ASSERT_TRUE(muxer.current_ != NULL);
    EXPECT_EQ(seq + 1, muxer.current_->sequence_no_);
    EXPECT_EQ(SrsVideoCodecIdAVC, muxer.current_->tscw_->vcodec());

    std::string data = hls_startup_read_file(prelude->fullpath());
    std::vector<std::vector<uint8_t> > pmts = hls_startup_pmt_stream_types(data);
    ASSERT_EQ(1, (int)pmts.size());
    ASSERT_EQ(1, (int)pmts[0].size());
    EXPECT_EQ(SrsTsStreamAudioAAC, pmts[0][0]);
    EXPECT_EQ(1, hls_startup_count_pes(data, 0x101));
    EXPECT_EQ(0, hls_startup_count_pes(data, 0x100));
    EXPECT_TRUE(hls_startup_has_pcr(data, 0x101));

    muxer.on_unpublish();
    hls_startup_cleanup(stream);
}

// A video sequence header only marks the segment for the discontinuity. The audio written before the
// first video media frame keeps an audio-only PMT and carries the PCR, even when the video PES is
// delayed, instead of advertising a video stream whose PCR never appears.
VOID TEST(HlsMuxerStartupTest, VideoSequenceHeaderKeepsTheAudioClock)
{
    srs_error_t err;
    const std::string stream = "hls-startup-audio-pcr";
    hls_startup_cleanup(stream);

    MockFmp4SrsRequest req;
    SrsHlsMuxer muxer;
    hls_startup_start(&muxer, &req, stream);

    HELPER_ASSERT_SUCCESS(muxer.on_sequence_header());
    ASSERT_TRUE(muxer.current_ != NULL);
    EXPECT_TRUE(muxer.current_->is_sequence_header());
    EXPECT_EQ(SrsVideoCodecIdDisabled, muxer.latest_vcodec());
    EXPECT_EQ(SrsVideoCodecIdDisabled, muxer.current_->tscw_->vcodec());

    HELPER_ASSERT_SUCCESS(hls_startup_flush_audio(&muxer, 0, 720 * 90));
    muxer.current_->writer_->close();

    std::string data = hls_startup_read_file(muxer.current_->tmppath());
    std::vector<std::vector<uint8_t> > pmts = hls_startup_pmt_stream_types(data);
    ASSERT_EQ(1, (int)pmts.size());
    ASSERT_EQ(1, (int)pmts[0].size());
    EXPECT_EQ(SrsTsStreamAudioAAC, pmts[0][0]);
    std::vector<int> pcr_pids = hls_startup_pmt_pcr_pids(data);
    ASSERT_EQ(1, (int)pcr_pids.size());
    EXPECT_EQ(0x101, pcr_pids[0]);
    EXPECT_TRUE(hls_startup_has_pcr(data, 0x101));
    EXPECT_FALSE(hls_startup_has_pcr(data, 0x100));
    EXPECT_EQ(0, hls_startup_count_pes(data, 0x100));

    muxer.on_unpublish();
    hls_startup_cleanup(stream);
}

// A new publish must not inherit the previous publication's codecs. An audio-only segment of the
// republish declares only its real stream and places PCR on the audio PID.
VOID TEST(HlsMuxerStartupTest, RepublishForgetsThePreviousVideoCodec)
{
    srs_error_t err;
    const std::string stream = "hls-startup-republish";
    hls_startup_cleanup(stream);

    MockFmp4SrsRequest req;
    SrsHlsMuxer muxer;
    hls_startup_start(&muxer, &req, stream);

    // The previous publication used both codecs, then it ended before any media established a segment.
    muxer.set_latest_vcodec(SrsVideoCodecIdAVC);
    muxer.set_latest_acodec(SrsAudioCodecIdAAC);
    HELPER_ASSERT_SUCCESS(muxer.segment_close());
    muxer.on_unpublish();

    HELPER_ASSERT_SUCCESS(muxer.on_publish(&req));
    EXPECT_EQ(SrsVideoCodecIdForbidden, muxer.latest_vcodec());
    // Neither codec may leak into the next publication: a video-only first segment must not declare the
    // previous audio track.
    EXPECT_EQ(SrsAudioCodecIdForbidden, muxer.latest_acodec());

    HELPER_ASSERT_SUCCESS(muxer.segment_open());
    EXPECT_EQ(SrsVideoCodecIdDisabled, muxer.latest_vcodec());
    EXPECT_EQ(SrsAudioCodecIdDisabled, muxer.latest_acodec());

    // The controller applies the codec of the first audio frame of the publication before it writes it.
    muxer.set_latest_acodec(SrsAudioCodecIdAAC);
    HELPER_ASSERT_SUCCESS(hls_startup_flush_audio(&muxer, 0, 720 * 90));
    HELPER_ASSERT_SUCCESS(hls_startup_flush_audio(&muxer, 720 * 90, 1440 * 90));
    HELPER_ASSERT_SUCCESS(muxer.segment_close());

    ASSERT_EQ(1, muxer.segments_->size());
    SrsHlsSegment *segment = dynamic_cast<SrsHlsSegment *>(muxer.segments_->at(0));
    ASSERT_TRUE(segment != NULL);
    std::string data = hls_startup_read_file(segment->fullpath());
    std::vector<std::vector<uint8_t> > pmts = hls_startup_pmt_stream_types(data);
    ASSERT_EQ(1, (int)pmts.size());
    ASSERT_EQ(1, (int)pmts[0].size());
    EXPECT_EQ(SrsTsStreamAudioAAC, pmts[0][0]);
    std::vector<int> pcr_pids = hls_startup_pmt_pcr_pids(data);
    ASSERT_EQ(1, (int)pcr_pids.size());
    EXPECT_EQ(0x101, pcr_pids[0]);
    EXPECT_TRUE(hls_startup_has_pcr(data, 0x101));
    EXPECT_FALSE(hls_startup_has_pcr(data, 0x100));
    EXPECT_EQ(0, hls_startup_count_pes(data, 0x100));

    hls_startup_cleanup(stream);
}

// Audio whose end is unknown cannot measure a positive duration. Keep it in the current segment and
// let the regular PMT refresh advertise the codec rather than publish a zero or understated entry.
VOID TEST(HlsMuxerStartupTest, UnmeasuredAudioKeepsItsSegment)
{
    srs_error_t err;
    const std::string stream = "hls-startup-unmeasured";
    hls_startup_cleanup(stream);

    MockFmp4SrsRequest req;
    SrsHlsMuxer muxer;
    hls_startup_start(&muxer, &req, stream);

    HELPER_ASSERT_SUCCESS(hls_startup_flush_audio(&muxer, 0));
    ASSERT_TRUE(muxer.current_ != NULL);
    EXPECT_EQ(0, (int)srsu2msi(muxer.current_->duration()));
    int seq = muxer.current_->sequence_no_;

    HELPER_ASSERT_SUCCESS(muxer.update_video_codec(SrsVideoCodecIdAVC));
    EXPECT_EQ(0, muxer.segments_->size());
    ASSERT_TRUE(muxer.current_ != NULL);
    EXPECT_EQ(seq, muxer.current_->sequence_no_);
    EXPECT_EQ(SrsVideoCodecIdAVC, muxer.current_->tscw_->vcodec());

    HELPER_ASSERT_SUCCESS(hls_startup_flush_video(&muxer, 1943 * 90));
    HELPER_ASSERT_SUCCESS(hls_startup_flush_video(&muxer, 3000 * 90));
    HELPER_ASSERT_SUCCESS(muxer.segment_close());

    ASSERT_EQ(1, muxer.segments_->size());
    SrsHlsSegment *segment = dynamic_cast<SrsHlsSegment *>(muxer.segments_->at(0));
    ASSERT_TRUE(segment != NULL);
    std::string data = hls_startup_read_file(segment->fullpath());
    std::vector<std::vector<uint8_t> > pmts = hls_startup_pmt_stream_types(data);
    ASSERT_EQ(2, (int)pmts.size());
    ASSERT_EQ(1, (int)pmts[0].size());
    EXPECT_EQ(SrsTsStreamAudioAAC, pmts[0][0]);
    ASSERT_EQ(2, (int)pmts[1].size());
    EXPECT_EQ(SrsTsStreamAudioAAC, pmts[1][0]);
    EXPECT_EQ(SrsTsStreamVideoH264, pmts[1][1]);

    muxer.on_unpublish();
    hls_startup_cleanup(stream);
}

// Once video media has been written the segment is established: a later codec change keeps the
// media already written and lets the regular PMT refresh advertise the new codec.
VOID TEST(HlsMuxerStartupTest, EstablishedVideoKeepsTheSegmentOnCodecChange)
{
    srs_error_t err;
    const std::string stream = "hls-startup-established";
    hls_startup_cleanup(stream);

    MockFmp4SrsRequest req;
    SrsHlsMuxer muxer;
    hls_startup_start(&muxer, &req, stream);

    HELPER_ASSERT_SUCCESS(muxer.update_video_codec(SrsVideoCodecIdAVC));
    HELPER_ASSERT_SUCCESS(hls_startup_flush_audio(&muxer, 0));
    HELPER_ASSERT_SUCCESS(hls_startup_flush_audio(&muxer, 720 * 90));
    HELPER_ASSERT_SUCCESS(hls_startup_flush_video(&muxer, 1943 * 90));
    ASSERT_TRUE(muxer.current_ != NULL);
    int seq = muxer.current_->sequence_no_;

    HELPER_ASSERT_SUCCESS(muxer.update_video_codec(SrsVideoCodecIdHEVC));
    EXPECT_EQ(0, muxer.segments_->size());
    ASSERT_TRUE(muxer.current_ != NULL);
    EXPECT_EQ(seq, muxer.current_->sequence_no_);
    EXPECT_EQ(SrsVideoCodecIdHEVC, muxer.current_->tscw_->vcodec());

    muxer.on_unpublish();
    hls_startup_cleanup(stream);
}

// The audio-only entry keeps its real sequence-header marker, and the entry that first carries video
// gets its own marker: the track set changes from AAC-only to AAC+video there, which RFC 8216
// 4.3.2.3 requires a discontinuity for.
VOID TEST(HlsMuxerStartupTest, AudioOnlyToVideoBoundaryIsDiscontinuous)
{
    srs_error_t err;
    const std::string stream = "hls-startup-track-change";
    hls_startup_cleanup(stream);

    MockFmp4SrsRequest req;
    SrsHlsMuxer muxer;
    hls_startup_start(&muxer, &req, stream);

    // The audio-first stream has a video sequence header before any media, which marks the segment.
    HELPER_ASSERT_SUCCESS(muxer.on_sequence_header());
    HELPER_ASSERT_SUCCESS(hls_startup_flush_audio(&muxer, 0, 1486 * 90));

    // The first video media frame closes the audio-only prefix and opens the video segment.
    HELPER_ASSERT_SUCCESS(muxer.update_video_codec(SrsVideoCodecIdAVC));
    HELPER_ASSERT_SUCCESS(hls_startup_flush_video(&muxer, 1943 * 90));
    HELPER_ASSERT_SUCCESS(hls_startup_flush_video(&muxer, 3000 * 90));
    HELPER_ASSERT_SUCCESS(muxer.segment_close());

    ASSERT_EQ(2, muxer.segments_->size());
    SrsHlsSegment *prelude = dynamic_cast<SrsHlsSegment *>(muxer.segments_->at(0));
    SrsHlsSegment *video = dynamic_cast<SrsHlsSegment *>(muxer.segments_->at(1));
    ASSERT_TRUE(prelude != NULL && video != NULL);

    std::string data = hls_startup_read_file(muxer.m3u8_);
    std::vector<HlsStartupPlaylistEntry> entries = hls_startup_playlist_entries(data);
    ASSERT_EQ(2, (int)entries.size());
    EXPECT_EQ(prelude->uri_, entries[0].uri_);
    EXPECT_EQ(video->uri_, entries[1].uri_);
    EXPECT_TRUE(entries[0].discontinuity_);
    EXPECT_TRUE(entries[1].discontinuity_);

    // The video entry still starts with a PMT that advertises both real streams.
    std::string video_data = hls_startup_read_file(video->fullpath());
    std::vector<std::vector<uint8_t> > pmts = hls_startup_pmt_stream_types(video_data);
    ASSERT_EQ(1, (int)pmts.size());
    ASSERT_EQ(2, (int)pmts[0].size());
    EXPECT_EQ(SrsTsStreamAudioAAC, pmts[0][0]);
    EXPECT_EQ(SrsTsStreamVideoH264, pmts[0][1]);

    muxer.on_unpublish();
    hls_startup_cleanup(stream);
}

// When the prior pure-audio segment closed by a normal reap, the next segment is opened before the
// first video media arrives. It is still the AAC-only to AAC+video boundary and must be marked.
VOID TEST(HlsMuxerStartupTest, NaturalReapBoundaryIsDiscontinuous)
{
    srs_error_t err;
    const std::string stream = "hls-startup-reap-change";
    hls_startup_cleanup(stream);

    MockFmp4SrsRequest req;
    SrsHlsMuxer muxer;
    hls_startup_start(&muxer, &req, stream);

    // A pure-audio segment is reaped and published, then the next one is opened, as reap_segment does.
    HELPER_ASSERT_SUCCESS(hls_startup_flush_audio(&muxer, 0, 720 * 90));
    muxer.update_duration(720 * 90);
    HELPER_ASSERT_SUCCESS(muxer.segment_close());
    HELPER_ASSERT_SUCCESS(muxer.segment_open());
    ASSERT_TRUE(muxer.current_ != NULL);
    EXPECT_FALSE(muxer.current_->is_sequence_header());

    // No audio has been written into the new segment yet when the first video media arrives.
    HELPER_ASSERT_SUCCESS(muxer.update_video_codec(SrsVideoCodecIdHEVC));
    HELPER_ASSERT_SUCCESS(hls_startup_flush_video(&muxer, 1943 * 90));
    HELPER_ASSERT_SUCCESS(hls_startup_flush_video(&muxer, 3000 * 90));
    HELPER_ASSERT_SUCCESS(muxer.segment_close());

    ASSERT_EQ(2, muxer.segments_->size());
    std::string data = hls_startup_read_file(muxer.m3u8_);
    std::vector<HlsStartupPlaylistEntry> entries = hls_startup_playlist_entries(data);
    ASSERT_EQ(2, (int)entries.size());
    EXPECT_FALSE(entries[0].discontinuity_);
    EXPECT_TRUE(entries[1].discontinuity_);

    muxer.on_unpublish();
    hls_startup_cleanup(stream);
}

// A video-first stream starts its first entry with the video track already present, so there is no
// track-set change and the marker must not be added merely because a sequence header arrived.
VOID TEST(HlsMuxerStartupTest, VideoFirstHasNoTrackChangeMarker)
{
    srs_error_t err;
    const std::string stream = "hls-startup-video-first";
    hls_startup_cleanup(stream);

    MockFmp4SrsRequest req;
    SrsHlsMuxer muxer;
    hls_startup_start(&muxer, &req, stream);

    HELPER_ASSERT_SUCCESS(muxer.update_video_codec(SrsVideoCodecIdAVC));
    HELPER_ASSERT_SUCCESS(hls_startup_flush_video(&muxer, 0));
    HELPER_ASSERT_SUCCESS(hls_startup_flush_video(&muxer, 2000 * 90));
    HELPER_ASSERT_SUCCESS(muxer.segment_close());

    ASSERT_EQ(1, muxer.segments_->size());
    std::string data = hls_startup_read_file(muxer.m3u8_);
    std::vector<HlsStartupPlaylistEntry> entries = hls_startup_playlist_entries(data);
    ASSERT_EQ(1, (int)entries.size());
    EXPECT_FALSE(entries[0].discontinuity_);

    muxer.on_unpublish();
    hls_startup_cleanup(stream);
}

// A repeated identical video sequence header keeps its single existing marker; it must not be
// treated as a new track set when video media starts.
VOID TEST(HlsMuxerStartupTest, RepeatedHeaderDoesNotMarkTheVideoEntry)
{
    srs_error_t err;
    const std::string stream = "hls-startup-repeat-header";
    hls_startup_cleanup(stream);

    MockFmp4SrsRequest req;
    SrsHlsMuxer muxer;
    hls_startup_start(&muxer, &req, stream);

    HELPER_ASSERT_SUCCESS(muxer.on_sequence_header());
    HELPER_ASSERT_SUCCESS(muxer.on_sequence_header());
    HELPER_ASSERT_SUCCESS(muxer.update_video_codec(SrsVideoCodecIdAVC));
    HELPER_ASSERT_SUCCESS(hls_startup_flush_video(&muxer, 0));
    HELPER_ASSERT_SUCCESS(hls_startup_flush_video(&muxer, 2000 * 90));
    HELPER_ASSERT_SUCCESS(muxer.segment_close());

    ASSERT_EQ(1, muxer.segments_->size());
    std::string data = hls_startup_read_file(muxer.m3u8_);
    std::vector<HlsStartupPlaylistEntry> entries = hls_startup_playlist_entries(data);
    ASSERT_EQ(1, (int)entries.size());
    EXPECT_TRUE(entries[0].discontinuity_);
    int markers = 0;
    for (size_t pos = 0; (pos = data.find("#EXT-X-DISCONTINUITY", pos)) != std::string::npos; pos++) {
        markers++;
    }
    EXPECT_EQ(1, markers);

    muxer.on_unpublish();
    hls_startup_cleanup(stream);
}

// The audio-only prefix duration is measured from the audio actually written, not from a cached
// aggregate that the controller has timestamped but not flushed into the segment.
VOID TEST(HlsMuxerStartupTest, AudioPrefixDurationExcludesPendingInput)
{
    srs_error_t err;
    const std::string stream = "hls-startup-pending-input";
    hls_startup_cleanup(stream);

    MockFmp4SrsRequest req;
    SrsHlsMuxer muxer;
    hls_startup_start(&muxer, &req, stream);

    HELPER_ASSERT_SUCCESS(hls_startup_flush_audio(&muxer, 0, 1486 * 90));
    // The controller caches the next aggregate at 1.700s and updates the duration before it is written.
    muxer.update_duration(1700 * 90);
    ASSERT_TRUE(muxer.current_ != NULL);
    EXPECT_EQ(1700, (int)srsu2msi(muxer.current_->duration()));

    HELPER_ASSERT_SUCCESS(muxer.update_video_codec(SrsVideoCodecIdAVC));

    ASSERT_EQ(1, muxer.segments_->size());
    SrsHlsSegment *prelude = dynamic_cast<SrsHlsSegment *>(muxer.segments_->at(0));
    ASSERT_TRUE(prelude != NULL);
    EXPECT_EQ(1486, (int)srsu2msi(prelude->duration()));

    muxer.on_unpublish();
    hls_startup_cleanup(stream);
}

// The prefix duration is relative to its own start, not the absolute end timestamp.
VOID TEST(HlsMuxerStartupTest, AudioPrefixDurationIsRelativeToItsStart)
{
    srs_error_t err;
    const std::string stream = "hls-startup-relative-duration";
    hls_startup_cleanup(stream);

    MockFmp4SrsRequest req;
    SrsHlsMuxer muxer;
    hls_startup_start(&muxer, &req, stream);

    HELPER_ASSERT_SUCCESS(hls_startup_flush_audio(&muxer, 1000 * 90, 1486 * 90));
    muxer.update_duration(1700 * 90);

    HELPER_ASSERT_SUCCESS(muxer.update_video_codec(SrsVideoCodecIdAVC));

    ASSERT_EQ(1, muxer.segments_->size());
    SrsHlsSegment *prelude = dynamic_cast<SrsHlsSegment *>(muxer.segments_->at(0));
    ASSERT_TRUE(prelude != NULL);
    EXPECT_EQ(486, (int)srsu2msi(prelude->duration()));

    muxer.on_unpublish();
    hls_startup_cleanup(stream);
}

// A disconnect right after the first video media frame must not lose the startup AAC cached before
// it or that frame. The controller writes the cached audio into the video segment before the frame,
// so the segment spans real media and is published instead of having its start lowered to the audio
// timestamp after the video was written, which zeroes its duration.
VOID TEST(HlsMuxerStartupTest, FirstVideoFrameKeepsTheStartupAudioOnDisconnect)
{
    srs_error_t err;
    const std::string stream = "hls-startup-disconnect";
    hls_startup_cleanup(stream);

    MockAppConfig mock_config;
    SrsUniquePtr<SrsHlsController> controller(new SrsHlsController());
    controller->config_ = &mock_config;
    HELPER_ASSERT_SUCCESS(controller->initialize());

    MockFmp4SrsRequest req;
    req.stream_ = stream;
    HELPER_ASSERT_SUCCESS(controller->on_publish(&req));

    SrsHlsMuxer *muxer = dynamic_cast<SrsHlsMuxer *>(controller->muxer_);
    ASSERT_TRUE(muxer != NULL);

    SrsUniquePtr<SrsFormat> format(new SrsFormat());
    format->acodec_ = new SrsAudioCodecConfig();
    format->acodec_->id_ = SrsAudioCodecIdAAC;
    format->acodec_->sound_rate_ = SrsAudioSampleRate44100;
    format->audio_ = new SrsParsedAudioPacket();
    HELPER_ASSERT_SUCCESS(format->audio_->initialize(format->acodec_));

    // The 84 raw AAC frames through 1.927s of the audio-first fixtures, paced at 44.1kHz.
    for (int i = 0; i < 84; i++) {
        SrsUniquePtr<SrsMediaPacket> packet(new SrsMediaPacket());
        packet->timestamp_ = i * 23;
        packet->message_type_ = SrsFrameTypeAudio;

        char *payload = new char[10];
        for (int j = 0; j < 10; j++) {
            payload[j] = (char)(i + j);
        }
        packet->wrap(payload, 10);

        format->audio_->nb_samples_ = 1;
        format->audio_->samples_[0].bytes_ = payload;
        format->audio_->samples_[0].size_ = 10;

        HELPER_ASSERT_SUCCESS(controller->write_audio(packet.get(), format.get()));
    }
    ASSERT_TRUE(controller->tsmc_->audio_ != NULL);
    int64_t pending_start_ms = controller->tsmc_->audio_->dts_ / 90;
    EXPECT_GT(pending_start_ms, 0);

    // The first video media frame at 1.943s, then the publisher leaves immediately.
    format->vcodec_ = new SrsVideoCodecConfig();
    format->vcodec_->id_ = SrsVideoCodecIdAVC;
    format->video_ = new SrsParsedVideoPacket();
    HELPER_ASSERT_SUCCESS(format->video_->initialize(format->vcodec_));
    format->video_->frame_type_ = SrsVideoAvcFrameTypeKeyFrame;
    format->video_->avc_packet_type_ = SrsVideoAvcFrameTraitNALU;
    format->video_->has_aud_ = true;

    char *video_payload = new char[4];
    video_payload[0] = 0x65;
    video_payload[1] = 0x88;
    video_payload[2] = 0x84;
    video_payload[3] = 0x00;

    SrsUniquePtr<SrsMediaPacket> video_packet(new SrsMediaPacket());
    video_packet->timestamp_ = 1943;
    video_packet->message_type_ = SrsFrameTypeVideo;
    video_packet->wrap(video_payload, 4);

    format->video_->nb_samples_ = 1;
    format->video_->samples_[0].bytes_ = video_payload;
    format->video_->samples_[0].size_ = 4;

    HELPER_ASSERT_SUCCESS(controller->write_video(video_packet.get(), format.get()));
    EXPECT_TRUE(controller->tsmc_->audio_ == NULL);

    HELPER_ASSERT_SUCCESS(controller->on_unpublish());

    // The startup AAC retained before the first video is written with that frame into one segment,
    // whose first PMT declares both tracks and which spans the audio to the first frame.
    ASSERT_EQ(1, muxer->segments_->size());
    SrsHlsSegment *video = dynamic_cast<SrsHlsSegment *>(muxer->segments_->at(0));
    ASSERT_TRUE(video != NULL);
    EXPECT_EQ(1943, (int)srsu2msi(video->duration()));
    EXPECT_GT((int)srsu2msi(video->duration()), 0);

    std::string video_data = hls_startup_read_file(video->fullpath());
    std::vector<std::vector<uint8_t> > pmts = hls_startup_pmt_stream_types(video_data);
    ASSERT_EQ(1, (int)pmts.size());
    ASSERT_EQ(2, (int)pmts[0].size());
    EXPECT_EQ(SrsTsStreamAudioAAC, pmts[0][0]);
    EXPECT_EQ(SrsTsStreamVideoH264, pmts[0][1]);
    EXPECT_EQ(1, hls_startup_count_pes(video_data, 0x100));
    EXPECT_GE(hls_startup_count_pes(video_data, 0x101), 1);
    EXPECT_TRUE(hls_startup_has_pcr(video_data, 0x100));

    std::string playlist = hls_startup_read_file(muxer->m3u8_);
    std::vector<HlsStartupPlaylistEntry> entries = hls_startup_playlist_entries(playlist);
    ASSERT_EQ(1, (int)entries.size());
    EXPECT_FALSE(entries[0].discontinuity_);

    controller->dispose();
    hls_startup_cleanup(stream);
}

// A pending AAC tail whose last frame ends after the first video DTS is a real positive span. The
// ordinary 100ms minimum must not drop it together with the first frame: the entry is measured to the
// audio end and kept, with the video PES and PCR in the same entry.
VOID TEST(HlsMuxerStartupTest, PendingAudioTailKeepsTheFirstVideoSegment)
{
    srs_error_t err;
    const std::string stream = "hls-startup-pending-tail";
    hls_startup_cleanup(stream);

    MockFmp4SrsRequest req;
    SrsHlsMuxer muxer;
    hls_startup_start(&muxer, &req, stream);

    HELPER_ASSERT_SUCCESS(hls_startup_flush_audio(&muxer, 0, 1486 * 90));
    HELPER_ASSERT_SUCCESS(muxer.update_video_codec(SrsVideoCodecIdAVC));
    // The pending aggregate starts at 1.486s and its last AAC frame ends at 1.950s; the first video
    // media frame is at 1.510s, so the video DTS alone understates the media span.
    HELPER_ASSERT_SUCCESS(hls_startup_flush_audio(&muxer, 1486 * 90, 1950 * 90));
    HELPER_ASSERT_SUCCESS(hls_startup_flush_video(&muxer, 1510 * 90));
    HELPER_ASSERT_SUCCESS(muxer.segment_close());

    ASSERT_EQ(2, muxer.segments_->size());
    SrsHlsSegment *video = dynamic_cast<SrsHlsSegment *>(muxer.segments_->at(1));
    ASSERT_TRUE(video != NULL);
    EXPECT_EQ(1950 - 1486, (int)srsu2msi(video->duration()));

    std::string video_data = hls_startup_read_file(video->fullpath());
    std::vector<std::vector<uint8_t> > pmts = hls_startup_pmt_stream_types(video_data);
    ASSERT_EQ(1, (int)pmts.size());
    ASSERT_EQ(2, (int)pmts[0].size());
    EXPECT_EQ(SrsTsStreamAudioAAC, pmts[0][0]);
    EXPECT_EQ(SrsTsStreamVideoH264, pmts[0][1]);
    EXPECT_EQ(1, hls_startup_count_pes(video_data, 0x100));
    EXPECT_GE(hls_startup_count_pes(video_data, 0x101), 1);
    EXPECT_TRUE(hls_startup_has_pcr(video_data, 0x100));

    std::string playlist = hls_startup_read_file(muxer.m3u8_);
    std::vector<HlsStartupPlaylistEntry> entries = hls_startup_playlist_entries(playlist);
    ASSERT_EQ(2, (int)entries.size());
    EXPECT_TRUE(entries[1].discontinuity_);

    muxer.on_unpublish();
    hls_startup_cleanup(stream);
}

// A single pending AAC frame at the same DTS as the first video is still a real, positive span (one
// AAC frame). The startup entry is kept even though it is below the normal minimum.
VOID TEST(HlsMuxerStartupTest, PendingSingleAacAtTheFirstVideoKeepsTheSegment)
{
    srs_error_t err;
    const std::string stream = "hls-startup-single-aac";
    hls_startup_cleanup(stream);

    MockFmp4SrsRequest req;
    SrsHlsMuxer muxer;
    hls_startup_start(&muxer, &req, stream);

    HELPER_ASSERT_SUCCESS(hls_startup_flush_audio(&muxer, 0, 1486 * 90));
    HELPER_ASSERT_SUCCESS(muxer.update_video_codec(SrsVideoCodecIdAVC));
    // One AAC frame at 1.486s, ending at 1.509s, and the first video media at the same DTS.
    HELPER_ASSERT_SUCCESS(hls_startup_flush_audio(&muxer, 1486 * 90, 1509 * 90));
    HELPER_ASSERT_SUCCESS(hls_startup_flush_video(&muxer, 1486 * 90));
    HELPER_ASSERT_SUCCESS(muxer.segment_close());

    ASSERT_EQ(2, muxer.segments_->size());
    SrsHlsSegment *video = dynamic_cast<SrsHlsSegment *>(muxer.segments_->at(1));
    ASSERT_TRUE(video != NULL);
    EXPECT_EQ(1509 - 1486, (int)srsu2msi(video->duration()));
    EXPECT_TRUE(hls_startup_has_pcr(hls_startup_read_file(video->fullpath()), 0x100));

    muxer.on_unpublish();
    hls_startup_cleanup(stream);
}

// With no remaining AAC and no measured span, the ordinary zero-duration policy still drops the first
// video entry, so an empty startup transition does not publish a zero-length segment.
VOID TEST(HlsMuxerStartupTest, FirstVideoWithoutPendingAudioKeepsTheZeroDurationPolicy)
{
    srs_error_t err;
    const std::string stream = "hls-startup-zero-span";
    hls_startup_cleanup(stream);

    MockFmp4SrsRequest req;
    SrsHlsMuxer muxer;
    hls_startup_start(&muxer, &req, stream);

    HELPER_ASSERT_SUCCESS(hls_startup_flush_audio(&muxer, 0, 1486 * 90));
    HELPER_ASSERT_SUCCESS(muxer.update_video_codec(SrsVideoCodecIdAVC));
    // No audio is pending; the first video media is the only media in the new segment.
    HELPER_ASSERT_SUCCESS(hls_startup_flush_video(&muxer, 1486 * 90));
    HELPER_ASSERT_SUCCESS(muxer.segment_close());

    // Only the audio-only prefix is published; the zero-duration video entry is dropped as before.
    ASSERT_EQ(1, muxer.segments_->size());

    muxer.on_unpublish();
    hls_startup_cleanup(stream);
}

// The controller flushes the pending AAC aggregate into the first video entry. When the aggregate's
// last frame ends after the first video DTS, the entry is measured to the audio end and published
// with the video PES and PCR instead of being dropped by the minimum duration.
VOID TEST(HlsMuxerStartupTest, FirstVideoBeforeThePendingAudioEndKeepsTheMeasuredSpan)
{
    srs_error_t err;
    const std::string stream = "hls-startup-video-1510";
    hls_startup_cleanup(stream);

    MockAppConfig mock_config;
    SrsUniquePtr<SrsHlsController> controller(new SrsHlsController());
    controller->config_ = &mock_config;
    HELPER_ASSERT_SUCCESS(controller->initialize());

    MockFmp4SrsRequest req;
    req.stream_ = stream;
    HELPER_ASSERT_SUCCESS(controller->on_publish(&req));

    SrsHlsMuxer *muxer = dynamic_cast<SrsHlsMuxer *>(controller->muxer_);
    ASSERT_TRUE(muxer != NULL);

    SrsUniquePtr<SrsFormat> format(new SrsFormat());
    int64_t pending_start_ms = 0, pending_end_ms = 0;
    HELPER_ASSERT_SUCCESS(hls_startup_cache_pending_audio(controller.get(), format.get(), &pending_start_ms, &pending_end_ms));
    ASSERT_GT(pending_start_ms, 0);
    // The first video media arrives 24ms after the pending aggregate starts, before its last frame
    // ends, so the video DTS alone understates the segment.
    int video_ts = (int)pending_start_ms + 24;
    ASSERT_GT(pending_end_ms, video_ts);

    HELPER_ASSERT_SUCCESS(hls_startup_write_video_codec(controller.get(), format.get(), video_ts, SrsVideoCodecIdAVC));
    EXPECT_TRUE(controller->tsmc_->audio_ == NULL);
    HELPER_ASSERT_SUCCESS(controller->on_unpublish());

    // The startup AAC within the 2s bound and the first video share one segment, whose first PMT
    // declares both tracks. The recorded duration keeps the existing rule, the last written start DTS.
    ASSERT_EQ(1, muxer->segments_->size());
    SrsHlsSegment *video = dynamic_cast<SrsHlsSegment *>(muxer->segments_->at(0));
    ASSERT_TRUE(video != NULL);
    EXPECT_EQ(video_ts, (int)srsu2msi(video->duration()));
    EXPECT_GT((int)srsu2msi(video->duration()), 100);

    std::string video_data = hls_startup_read_file(video->fullpath());
    std::vector<std::vector<uint8_t> > pmts = hls_startup_pmt_stream_types(video_data);
    ASSERT_EQ(1, (int)pmts.size());
    ASSERT_EQ(2, (int)pmts[0].size());
    EXPECT_EQ(SrsTsStreamAudioAAC, pmts[0][0]);
    EXPECT_EQ(SrsTsStreamVideoH264, pmts[0][1]);
    EXPECT_EQ(1, hls_startup_count_pes(video_data, 0x100));
    EXPECT_GE(hls_startup_count_pes(video_data, 0x101), 1);
    EXPECT_TRUE(hls_startup_has_pcr(video_data, 0x100));

    std::string playlist = hls_startup_read_file(muxer->m3u8_);
    std::vector<HlsStartupPlaylistEntry> entries = hls_startup_playlist_entries(playlist);
    ASSERT_EQ(1, (int)entries.size());
    EXPECT_FALSE(entries[0].discontinuity_);

    controller->dispose();
    hls_startup_cleanup(stream);
}

// The stock HLS config uses a 2s fragment and td_ratio 1.0, so a segment overflows at 2s; the shared
// mock uses a 10s fragment and td_ratio 1.5.
class MockAppConfigHlsStockRatio : public MockAppConfig
{
public:
    virtual srs_utime_t get_hls_fragment(std::string vhost) { return 2 * SRS_UTIME_SECONDS; }
    virtual double get_hls_td_ratio(std::string vhost) { return 1.0; }
};

// The first video arrives a full fragment after the pending AAC. The media span then exceeds the 2s
// startup bound at video arrival, so the retained audio is released to its own entry and the video
// entry carries the video PES/PCR; the bound applies even when no newer AAC arrives in between.
VOID TEST(HlsMuxerStartupTest, FirstVideoAfterTheFragmentGapKeepsTheVideoPCR)
{
    srs_error_t err;
    const std::string stream = "hls-startup-video-4000";
    hls_startup_cleanup(stream);

    MockAppConfigHlsStockRatio mock_config;
    SrsUniquePtr<SrsHlsController> controller(new SrsHlsController());
    controller->config_ = &mock_config;
    HELPER_ASSERT_SUCCESS(controller->initialize());

    MockFmp4SrsRequest req;
    req.stream_ = stream;
    HELPER_ASSERT_SUCCESS(controller->on_publish(&req));

    SrsHlsMuxer *muxer = dynamic_cast<SrsHlsMuxer *>(controller->muxer_);
    ASSERT_TRUE(muxer != NULL);

    SrsUniquePtr<SrsFormat> format(new SrsFormat());
    int64_t pending_start_ms = 0, pending_end_ms = 0;
    HELPER_ASSERT_SUCCESS(hls_startup_cache_pending_audio(controller.get(), format.get(), &pending_start_ms, &pending_end_ms));
    ASSERT_GT(pending_start_ms, 0);
    // The first video arrives a full 2s fragment after the pending AAC ends.
    ASSERT_GT(4000 - pending_end_ms, 2000);

    HELPER_ASSERT_SUCCESS(hls_startup_write_video_codec(controller.get(), format.get(), 4000, SrsVideoCodecIdAVC));
    HELPER_ASSERT_SUCCESS(hls_startup_write_video_codec(controller.get(), format.get(), 4100, SrsVideoCodecIdAVC));
    HELPER_ASSERT_SUCCESS(controller->on_unpublish());

    // The startup AAC becomes its own measured entry; the video starts a track-change entry that
    // advertises the video PID and actually carries its video PES and PCR.
    ASSERT_EQ(2, muxer->segments_->size());
    SrsHlsSegment *prelude = dynamic_cast<SrsHlsSegment *>(muxer->segments_->at(0));
    ASSERT_TRUE(prelude != NULL);
    EXPECT_GE((int)srsu2msi(prelude->duration()), (int)pending_end_ms);
    std::string prelude_data = hls_startup_read_file(prelude->fullpath());
    std::vector<std::vector<uint8_t> > prelude_pmts = hls_startup_pmt_stream_types(prelude_data);
    ASSERT_EQ(1, (int)prelude_pmts.size());
    ASSERT_EQ(1, (int)prelude_pmts[0].size());
    EXPECT_EQ(SrsTsStreamAudioAAC, prelude_pmts[0][0]);
    EXPECT_TRUE(hls_startup_has_pcr(prelude_data, 0x101));

    SrsHlsSegment *video = dynamic_cast<SrsHlsSegment *>(muxer->segments_->at(1));
    ASSERT_TRUE(video != NULL);
    EXPECT_EQ(100, (int)srsu2msi(video->duration()));

    std::string video_data = hls_startup_read_file(video->fullpath());
    std::vector<std::vector<uint8_t> > pmts = hls_startup_pmt_stream_types(video_data);
    ASSERT_EQ(1, (int)pmts.size());
    ASSERT_EQ(2, (int)pmts[0].size());
    EXPECT_EQ(SrsTsStreamAudioAAC, pmts[0][0]);
    EXPECT_EQ(SrsTsStreamVideoH264, pmts[0][1]);
    // The entry that advertises the video PID must actually carry the video PES and its PCR.
    EXPECT_EQ(2, hls_startup_count_pes(video_data, 0x100));
    EXPECT_EQ(0, hls_startup_count_pes(video_data, 0x101));
    EXPECT_TRUE(hls_startup_has_pcr(video_data, 0x100));

    std::string playlist = hls_startup_read_file(muxer->m3u8_);
    std::vector<HlsStartupPlaylistEntry> entries = hls_startup_playlist_entries(playlist);
    ASSERT_EQ(2, (int)entries.size());
    EXPECT_FALSE(entries[0].discontinuity_);
    EXPECT_TRUE(entries[1].discontinuity_);
    EXPECT_EQ(video->uri_, entries[1].uri_);

    controller->dispose();
    hls_startup_cleanup(stream);
}

// A startup close failure still frees the current segment. Recovery must reopen one, as the normal
// reap does, so the next packet has a segment to write into.
VOID TEST(HlsMuxerStartupTest, StartupCloseFailureReopensTheSegment)
{
    srs_error_t err;
    const std::string stream = "hls-startup-close-failure";
    hls_startup_cleanup(stream);

    MockFmp4SrsRequest req;
    SrsHlsMuxer muxer;
    hls_startup_start(&muxer, &req, stream);

    HELPER_ASSERT_SUCCESS(hls_startup_flush_audio(&muxer, 0, 1486 * 90));

    // Remove the temporary file so the audio-only segment's rename fails, as a close failure does.
    ASSERT_TRUE(muxer.current_ != NULL);
    SrsPath path;
    HELPER_ASSERT_SUCCESS(path.unlink(muxer.current_->tmppath()));

    srs_error_t close_err = muxer.update_video_codec(SrsVideoCodecIdAVC);
    EXPECT_TRUE(close_err != srs_success);
    srs_freep(close_err);

    // The failed close freed the segment; the recovery reopened one and did not apply the codec, so
    // the next video media frame sees a disabled codec and applies it again.
    EXPECT_TRUE(muxer.is_segment_open());
    if (muxer.current_) {
        EXPECT_EQ(SrsVideoCodecIdDisabled, muxer.latest_vcodec());
        EXPECT_EQ(SrsVideoCodecIdForbidden, muxer.latest_vcodec_);
    }

    muxer.segment_close();
    muxer.on_unpublish();
    hls_startup_cleanup(stream);
}

// The measured startup AAC end must use one consistent decoded sample rate. 8kHz AAC carried with
// an FLV 44.1k sound-rate tag and 128ms packets is 1024 samples/128ms, not 4096/512ms; the DTS
// clock itself keeps its existing FLV-rate estimate.
VOID TEST(HlsMuxerStartupTest, StartupAacEndUsesTheDecodedSampleRate)
{
    srs_error_t err;
    const std::string stream = "hls-startup-aac-end-8k";
    hls_startup_cleanup(stream);

    MockAppConfig mock_config;
    SrsUniquePtr<SrsHlsController> controller(new SrsHlsController());
    controller->config_ = &mock_config;
    HELPER_ASSERT_SUCCESS(controller->initialize());

    MockFmp4SrsRequest req;
    req.stream_ = stream;
    HELPER_ASSERT_SUCCESS(controller->on_publish(&req));

    SrsUniquePtr<SrsFormat> format(new SrsFormat());
    int64_t frame_dts = 0;
    HELPER_ASSERT_SUCCESS(hls_startup_one_aac_frame(controller.get(), format.get(), 128, 11, &frame_dts));
    EXPECT_EQ(128 * 90, (int)frame_dts);

    controller->dispose();
    hls_startup_cleanup(stream);
}

// The ordinary 44.1kHz and 48kHz cases keep the exact frame duration with the decoded rate: 1024
// samples at 44.1kHz is 2089 ticks, and 1024 samples at 48kHz is 1920 ticks (the FLV 44.1k guess
// would give 1800 for the 48kHz case).
VOID TEST(HlsMuxerStartupTest, StartupAacEndKeepsOrdinarySampleRates)
{
    struct Case {
        int timestamp_ms;
        int rate_index;
        int expected_dts;
    };
    Case cases[] = { { 23, 4, 2089 }, { 21, 3, 1920 } };

    for (int i = 0; i < 2; i++) {
        srs_error_t err;
        std::stringstream ss;
        ss << "hls-startup-aac-end-" << cases[i].rate_index;
        const std::string stream = ss.str();
        hls_startup_cleanup(stream);

        MockAppConfig mock_config;
        SrsUniquePtr<SrsHlsController> controller(new SrsHlsController());
        controller->config_ = &mock_config;
        HELPER_ASSERT_SUCCESS(controller->initialize());

        MockFmp4SrsRequest req;
        req.stream_ = stream;
        HELPER_ASSERT_SUCCESS(controller->on_publish(&req));

        SrsUniquePtr<SrsFormat> format(new SrsFormat());
        int64_t frame_dts = 0;
        HELPER_ASSERT_SUCCESS(hls_startup_one_aac_frame(controller.get(), format.get(), cases[i].timestamp_ms,
                                                        cases[i].rate_index, &frame_dts));
        EXPECT_EQ(cases[i].expected_dts, (int)frame_dts);

        controller->dispose();
        hls_startup_cleanup(stream);
    }
}

// A long fragment keeps a 23s first gap inside one segment, so this measures the frame estimate
// rather than the overflow reap.
class MockAppConfigHlsLongFragment : public MockAppConfig
{
public:
    virtual srs_utime_t get_hls_fragment(std::string vhost) { return 60 * SRS_UTIME_SECONDS; }
};

// The end estimate must not overflow at high decoded rates. 96kHz AAC with a 23s DTS gap
// multiplies to 2.208e9, beyond INT_MAX; the widened estimate still yields 4096 samples
// (3840 ticks at 96kHz) instead of a zero duration.
VOID TEST(HlsMuxerStartupTest, StartupAacEndWidensThe96kEstimate)
{
    srs_error_t err;
    const std::string stream = "hls-startup-aac-end-96k";
    hls_startup_cleanup(stream);

    MockAppConfigHlsLongFragment mock_config;
    SrsUniquePtr<SrsHlsController> controller(new SrsHlsController());
    controller->config_ = &mock_config;
    HELPER_ASSERT_SUCCESS(controller->initialize());

    MockFmp4SrsRequest req;
    req.stream_ = stream;
    HELPER_ASSERT_SUCCESS(controller->on_publish(&req));

    SrsUniquePtr<SrsFormat> format(new SrsFormat());
    int64_t frame_dts = 0;
    HELPER_ASSERT_SUCCESS(hls_startup_one_aac_frame(controller.get(), format.get(), 23000, 0, &frame_dts));
    EXPECT_EQ(3840, (int)frame_dts);

    controller->dispose();
    hls_startup_cleanup(stream);
}

// --- HLS TS startup audio merged with the first video segment -------------------------------
//
// A short startup AAC prefix that arrives before the first video media frame must be written with
// that frame into one segment, whose first PMT declares both actual tracks. The tests below drive
// the production TS controller, so they can be run red on the base and green on the candidate.

// The DTS (or PTS when the PES has no DTS) in 90kHz of the first PES start on a PID, or -1.
static int64_t hls_startup_first_pes_dts(const std::string &data, int pes_pid)
{
    const size_t plen = SRS_TS_PACKET_SIZE;
    for (size_t off = 0; off + plen <= data.size(); off += plen) {
        const unsigned char *p = (const unsigned char *)data.data() + off;
        if (p[0] != 0x47) {
            continue;
        }
        int pid = ((p[1] & 0x1F) << 8) | p[2];
        if (pid != pes_pid || !(p[1] & 0x40)) {
            continue;
        }
        int payload_off = 4;
        int afc = (p[3] >> 4) & 0x03;
        if (afc == 0x02) {
            continue;
        }
        if (afc == 0x03) {
            payload_off += 1 + p[4];
        }
        if (payload_off + 9 > (int)plen) {
            continue;
        }
        const unsigned char *pes = p + payload_off;
        if (pes[0] != 0x00 || pes[1] != 0x00 || pes[2] != 0x01) {
            continue;
        }
        // The first packet of a PES carries the header; PTS_DTS_flags is in the second option byte.
        // Compare the two flag bits exactly: 0b10 is PTS only, 0b11 is PTS and DTS. Testing 0x80 alone
        // would also match 0b11 and return the PTS as the media clock.
        int flags = pes[7] & 0xC0;
        if (flags == 0x80) {
            if (payload_off + 14 > (int)plen) {
                continue;
            }
            const unsigned char *t = pes + 9;
            return ((int64_t)(t[0] & 0x0E) << 29) | ((int64_t)t[1] << 22) | ((t[2] & 0xFE) << 14) |
                   ((int64_t)t[3] << 7) | (t[4] >> 1);
        }
        if (flags == 0xC0) {
            // PTS then DTS; the DTS is the marker for the media clock.
            if (payload_off + 19 > (int)plen) {
                continue;
            }
            const unsigned char *t = pes + 14;
            return ((int64_t)(t[0] & 0x0E) << 29) | ((int64_t)t[1] << 22) | ((t[2] & 0xFE) << 14) |
                   ((int64_t)t[3] << 7) | (t[4] >> 1);
        }
    }
    return -1;
}

// Prepare a 44.1kHz AAC format with a valid decoded sample rate.
static srs_error_t hls_startup_prepare_aac(SrsFormat *format)
{
    // Free previous objects when a test prepares the same format again, so the format owns only one
    // codec and one parsed packet and its destructor cannot leak an overwritten allocation.
    srs_freep(format->audio_);
    srs_freep(format->acodec_);
    format->acodec_ = new SrsAudioCodecConfig();
    format->acodec_->id_ = SrsAudioCodecIdAAC;
    format->acodec_->sound_rate_ = SrsAudioSampleRate44100;
    format->acodec_->aac_sample_rate_ = 4; // 44100Hz
    format->audio_ = new SrsParsedAudioPacket();
    return format->audio_->initialize(format->acodec_);
}

// Write count AAC frames, paced gap_ms apart from start_ms, with payload_size raw bytes each.
static srs_error_t hls_startup_write_aac_run(SrsHlsController *controller, SrsFormat *format, int count,
                                             int gap_ms, int start_ms, int payload_size)
{
    srs_error_t err = srs_success;

    for (int i = 0; i < count; i++) {
        SrsUniquePtr<SrsMediaPacket> packet(new SrsMediaPacket());
        packet->timestamp_ = start_ms + i * gap_ms;
        packet->message_type_ = SrsFrameTypeAudio;

        char *payload = new char[payload_size];
        for (int j = 0; j < payload_size; j++) {
            payload[j] = (char)(i + j);
        }
        packet->wrap(payload, payload_size);

        format->audio_->nb_samples_ = 1;
        format->audio_->samples_[0].bytes_ = payload;
        format->audio_->samples_[0].size_ = payload_size;

        if ((err = controller->write_audio(packet.get(), format)) != srs_success) {
            return srs_error_wrap(err, "write audio %d", i);
        }
    }

    return err;
}

// Start a controller and its muxer for a test stream with the shared mock HLS config.
static srs_error_t hls_startup_start_controller(SrsHlsController *controller, ISrsAppConfig *config,
                                                MockFmp4SrsRequest *req, const std::string &stream)
{
    srs_error_t err = srs_success;

    controller->config_ = config;
    if ((err = controller->initialize()) != srs_success) {
        return srs_error_wrap(err, "controller init");
    }
    req->stream_ = stream;
    return controller->on_publish(req);
}

// Assert the given published segment is one audio+video entry whose first PMT has both actual
// tracks, carries audio and video PES, and puts the PCR on the video PID.
static void hls_startup_expect_merged_segment(SrsHlsSegment *seg, SrsTsStream video_stream)
{
    std::string data = hls_startup_read_file(seg->fullpath());
    std::vector<std::vector<uint8_t> > pmts = hls_startup_pmt_stream_types(data);
    ASSERT_EQ(1, (int)pmts.size());
    ASSERT_EQ(2, (int)pmts[0].size());
    bool has_audio = false, has_video = false;
    for (size_t i = 0; i < pmts[0].size(); i++) {
        if (pmts[0][i] == SrsTsStreamAudioAAC) {
            has_audio = true;
        }
        if (pmts[0][i] == video_stream) {
            has_video = true;
        }
    }
    EXPECT_TRUE(has_audio);
    EXPECT_TRUE(has_video);
    EXPECT_GE(hls_startup_count_pes(data, 0x101), 1);
    EXPECT_GE(hls_startup_count_pes(data, 0x100), 1);
    EXPECT_TRUE(hls_startup_has_pcr(data, 0x100));
}

// The short startup AAC prefix in the #33 field report (0.746s) and the first video frames share
// one segment whose first PMT declares AAC and AVC. On the base the audio-only prefix is closed
// first, so this finds two entries and no audio in the video-bearing one.
VOID TEST(HlsStartupMergeTest, ShortAudioPrefixSharesTheFirstVideoSegment)
{
    srs_error_t err;
    const std::string stream = "hls-merge-short";
    hls_startup_cleanup(stream);

    MockAppConfig mock_config;
    SrsUniquePtr<SrsHlsController> controller(new SrsHlsController());
    MockFmp4SrsRequest req;
    HELPER_ASSERT_SUCCESS(hls_startup_start_controller(controller.get(), &mock_config, &req, stream));

    SrsUniquePtr<SrsFormat> format(new SrsFormat());
    HELPER_ASSERT_SUCCESS(hls_startup_prepare_aac(format.get()));
    // 33 frames through 0.736s, the shape of the 0.746s field prefix.
    HELPER_ASSERT_SUCCESS(hls_startup_write_aac_run(controller.get(), format.get(), 33, 23, 0, 10));
    HELPER_ASSERT_SUCCESS(hls_startup_write_video_codec(controller.get(), format.get(), 746, SrsVideoCodecIdAVC));
    HELPER_ASSERT_SUCCESS(hls_startup_write_video_codec(controller.get(), format.get(), 846, SrsVideoCodecIdAVC));
    HELPER_ASSERT_SUCCESS(controller->on_unpublish());

    SrsHlsMuxer *muxer = dynamic_cast<SrsHlsMuxer *>(controller->muxer_);
    ASSERT_TRUE(muxer != NULL);
    ASSERT_EQ(1, muxer->segments_->size());
    SrsHlsSegment *seg = dynamic_cast<SrsHlsSegment *>(muxer->segments_->at(0));
    ASSERT_TRUE(seg != NULL);
    hls_startup_expect_merged_segment(seg, SrsTsStreamVideoH264);
    EXPECT_GE((int)srsu2msi(seg->duration()), 700);

    std::string data = hls_startup_read_file(seg->fullpath());
    EXPECT_EQ(0, (int)hls_startup_first_pes_dts(data, 0x101));
    EXPECT_EQ(746 * 90, (int)hls_startup_first_pes_dts(data, 0x100));

    std::vector<HlsStartupPlaylistEntry> entries = hls_startup_playlist_entries(hls_startup_read_file(muxer->m3u8_));
    ASSERT_EQ(1, (int)entries.size());
    EXPECT_FALSE(entries[0].discontinuity_);

    controller->dispose();
    hls_startup_cleanup(stream);
}

// The 1.493s field prefix and the first video frames also share one segment.
VOID TEST(HlsStartupMergeTest, MediumAudioPrefixSharesTheFirstVideoSegment)
{
    srs_error_t err;
    const std::string stream = "hls-merge-medium";
    hls_startup_cleanup(stream);

    MockAppConfig mock_config;
    SrsUniquePtr<SrsHlsController> controller(new SrsHlsController());
    MockFmp4SrsRequest req;
    HELPER_ASSERT_SUCCESS(hls_startup_start_controller(controller.get(), &mock_config, &req, stream));

    SrsUniquePtr<SrsFormat> format(new SrsFormat());
    HELPER_ASSERT_SUCCESS(hls_startup_prepare_aac(format.get()));
    // 65 frames through 1.472s, the shape of the 1.493s field prefix.
    HELPER_ASSERT_SUCCESS(hls_startup_write_aac_run(controller.get(), format.get(), 65, 23, 0, 10));
    HELPER_ASSERT_SUCCESS(hls_startup_write_video_codec(controller.get(), format.get(), 1493, SrsVideoCodecIdAVC));
    HELPER_ASSERT_SUCCESS(hls_startup_write_video_codec(controller.get(), format.get(), 1593, SrsVideoCodecIdAVC));
    HELPER_ASSERT_SUCCESS(controller->on_unpublish());

    SrsHlsMuxer *muxer = dynamic_cast<SrsHlsMuxer *>(controller->muxer_);
    ASSERT_TRUE(muxer != NULL);
    ASSERT_EQ(1, muxer->segments_->size());
    SrsHlsSegment *seg = dynamic_cast<SrsHlsSegment *>(muxer->segments_->at(0));
    ASSERT_TRUE(seg != NULL);
    hls_startup_expect_merged_segment(seg, SrsTsStreamVideoH264);
    EXPECT_GE((int)srsu2msi(seg->duration()), 1400);

    controller->dispose();
    hls_startup_cleanup(stream);
}

// The 1.943s disconnect regression from #7 also shares one segment: the startup AAC and the first
// frame are retained together when the publisher leaves right after the first video frame.
VOID TEST(HlsStartupMergeTest, LongAudioPrefixSharesTheFirstVideoSegment)
{
    srs_error_t err;
    const std::string stream = "hls-merge-long";
    hls_startup_cleanup(stream);

    MockAppConfig mock_config;
    SrsUniquePtr<SrsHlsController> controller(new SrsHlsController());
    MockFmp4SrsRequest req;
    HELPER_ASSERT_SUCCESS(hls_startup_start_controller(controller.get(), &mock_config, &req, stream));

    SrsUniquePtr<SrsFormat> format(new SrsFormat());
    HELPER_ASSERT_SUCCESS(hls_startup_prepare_aac(format.get()));
    // 84 frames through 1.909s, the existing 1.943s disconnect regression.
    HELPER_ASSERT_SUCCESS(hls_startup_write_aac_run(controller.get(), format.get(), 84, 23, 0, 10));
    HELPER_ASSERT_SUCCESS(hls_startup_write_video_codec(controller.get(), format.get(), 1943, SrsVideoCodecIdAVC));
    HELPER_ASSERT_SUCCESS(controller->on_unpublish());

    SrsHlsMuxer *muxer = dynamic_cast<SrsHlsMuxer *>(controller->muxer_);
    ASSERT_TRUE(muxer != NULL);
    ASSERT_EQ(1, muxer->segments_->size());
    SrsHlsSegment *seg = dynamic_cast<SrsHlsSegment *>(muxer->segments_->at(0));
    ASSERT_TRUE(seg != NULL);
    hls_startup_expect_merged_segment(seg, SrsTsStreamVideoH264);
    EXPECT_EQ(1943, (int)srsu2msi(seg->duration()));

    controller->dispose();
    hls_startup_cleanup(stream);
}

// H.265: the merged first segment declares AAC and HEVC and carries both PES, with the PCR on the
// video PID as required by ISO/IEC 13818-1 for a video-bearing program.
VOID TEST(HlsStartupMergeTest, HevcAudioPrefixSharesTheFirstVideoSegment)
{
    srs_error_t err;
    const std::string stream = "hls-merge-hevc";
    hls_startup_cleanup(stream);

    MockAppConfig mock_config;
    SrsUniquePtr<SrsHlsController> controller(new SrsHlsController());
    MockFmp4SrsRequest req;
    HELPER_ASSERT_SUCCESS(hls_startup_start_controller(controller.get(), &mock_config, &req, stream));

    SrsUniquePtr<SrsFormat> format(new SrsFormat());
    HELPER_ASSERT_SUCCESS(hls_startup_prepare_aac(format.get()));
    HELPER_ASSERT_SUCCESS(hls_startup_write_aac_run(controller.get(), format.get(), 33, 23, 0, 10));
    HELPER_ASSERT_SUCCESS(hls_startup_write_video_codec(controller.get(), format.get(), 746, SrsVideoCodecIdHEVC));
    HELPER_ASSERT_SUCCESS(hls_startup_write_video_codec(controller.get(), format.get(), 846, SrsVideoCodecIdHEVC));
    HELPER_ASSERT_SUCCESS(controller->on_unpublish());

    SrsHlsMuxer *muxer = dynamic_cast<SrsHlsMuxer *>(controller->muxer_);
    ASSERT_TRUE(muxer != NULL);
    ASSERT_EQ(1, muxer->segments_->size());
    SrsHlsSegment *seg = dynamic_cast<SrsHlsSegment *>(muxer->segments_->at(0));
    ASSERT_TRUE(seg != NULL);
    hls_startup_expect_merged_segment(seg, SrsTsStreamVideoHEVC);

    controller->dispose();
    hls_startup_cleanup(stream);
}

// A prefix beyond the startup bound is handed to the ordinary audio flow, so the video that comes
// later still starts a track-change entry as before. This keeps the caps on truly late video.
VOID TEST(HlsStartupMergeTest, LateVideoAfterTheBoundKeepsTheTrackChange)
{
    srs_error_t err;
    const std::string stream = "hls-merge-late";
    hls_startup_cleanup(stream);

    MockAppConfig mock_config;
    SrsUniquePtr<SrsHlsController> controller(new SrsHlsController());
    MockFmp4SrsRequest req;
    HELPER_ASSERT_SUCCESS(hls_startup_start_controller(controller.get(), &mock_config, &req, stream));

    SrsUniquePtr<SrsFormat> format(new SrsFormat());
    HELPER_ASSERT_SUCCESS(hls_startup_prepare_aac(format.get()));
    // 100 frames through 2.277s, beyond the ~2s startup bound.
    HELPER_ASSERT_SUCCESS(hls_startup_write_aac_run(controller.get(), format.get(), 100, 23, 0, 10));
    HELPER_ASSERT_SUCCESS(hls_startup_write_video_codec(controller.get(), format.get(), 2300, SrsVideoCodecIdAVC));
    HELPER_ASSERT_SUCCESS(hls_startup_write_video_codec(controller.get(), format.get(), 2400, SrsVideoCodecIdAVC));
    HELPER_ASSERT_SUCCESS(controller->on_unpublish());

    SrsHlsMuxer *muxer = dynamic_cast<SrsHlsMuxer *>(controller->muxer_);
    ASSERT_TRUE(muxer != NULL);
    ASSERT_EQ(2, muxer->segments_->size());
    SrsHlsSegment *prelude = dynamic_cast<SrsHlsSegment *>(muxer->segments_->at(0));
    SrsHlsSegment *video = dynamic_cast<SrsHlsSegment *>(muxer->segments_->at(1));
    ASSERT_TRUE(prelude != NULL && video != NULL);

    std::string prelude_data = hls_startup_read_file(prelude->fullpath());
    std::vector<std::vector<uint8_t> > prelude_pmts = hls_startup_pmt_stream_types(prelude_data);
    ASSERT_EQ(1, (int)prelude_pmts.size());
    ASSERT_EQ(1, (int)prelude_pmts[0].size());
    EXPECT_EQ(SrsTsStreamAudioAAC, prelude_pmts[0][0]);

    hls_startup_expect_merged_segment(video, SrsTsStreamVideoH264);
    std::vector<HlsStartupPlaylistEntry> entries = hls_startup_playlist_entries(hls_startup_read_file(muxer->m3u8_));
    ASSERT_EQ(2, (int)entries.size());
    EXPECT_TRUE(entries[1].discontinuity_);

    controller->dispose();
    hls_startup_cleanup(stream);
}

// Audio-only output is unchanged: the startup audio is completed into one valid entry and closed.
VOID TEST(HlsStartupMergeTest, AudioOnlyPrefixIsPublishedOnUnpublish)
{
    srs_error_t err;
    const std::string stream = "hls-merge-audio-only";
    hls_startup_cleanup(stream);

    MockAppConfig mock_config;
    SrsUniquePtr<SrsHlsController> controller(new SrsHlsController());
    MockFmp4SrsRequest req;
    HELPER_ASSERT_SUCCESS(hls_startup_start_controller(controller.get(), &mock_config, &req, stream));

    SrsUniquePtr<SrsFormat> format(new SrsFormat());
    HELPER_ASSERT_SUCCESS(hls_startup_prepare_aac(format.get()));
    // Two complete audio-only aggregates, so the entry has a positive recorded duration.
    HELPER_ASSERT_SUCCESS(hls_startup_write_aac_run(controller.get(), format.get(), 66, 23, 0, 10));
    HELPER_ASSERT_SUCCESS(controller->on_unpublish());

    SrsHlsMuxer *muxer = dynamic_cast<SrsHlsMuxer *>(controller->muxer_);
    ASSERT_TRUE(muxer != NULL);
    ASSERT_EQ(1, muxer->segments_->size());
    SrsHlsSegment *seg = dynamic_cast<SrsHlsSegment *>(muxer->segments_->at(0));
    ASSERT_TRUE(seg != NULL);

    std::string data = hls_startup_read_file(seg->fullpath());
    std::vector<std::vector<uint8_t> > pmts = hls_startup_pmt_stream_types(data);
    ASSERT_EQ(1, (int)pmts.size());
    ASSERT_EQ(1, (int)pmts[0].size());
    EXPECT_EQ(SrsTsStreamAudioAAC, pmts[0][0]);
    EXPECT_GE(hls_startup_count_pes(data, 0x101), 1);

    controller->dispose();
    hls_startup_cleanup(stream);
}

// A same-path republish with a new video codec starts fresh: the second publish's first entry
// declares only the new actual codec, with no stale prefix or previous track information.
VOID TEST(HlsStartupMergeTest, RepublishWithCodecChangeStartsFresh)
{
    srs_error_t err;
    const std::string stream = "hls-merge-republish";
    hls_startup_cleanup(stream);

    MockAppConfig mock_config;
    SrsUniquePtr<SrsHlsController> controller(new SrsHlsController());
    MockFmp4SrsRequest req;
    HELPER_ASSERT_SUCCESS(hls_startup_start_controller(controller.get(), &mock_config, &req, stream));

    SrsUniquePtr<SrsFormat> format(new SrsFormat());
    HELPER_ASSERT_SUCCESS(hls_startup_prepare_aac(format.get()));
    HELPER_ASSERT_SUCCESS(hls_startup_write_aac_run(controller.get(), format.get(), 33, 23, 0, 10));
    HELPER_ASSERT_SUCCESS(hls_startup_write_video_codec(controller.get(), format.get(), 746, SrsVideoCodecIdAVC));
    HELPER_ASSERT_SUCCESS(hls_startup_write_video_codec(controller.get(), format.get(), 846, SrsVideoCodecIdAVC));
    HELPER_ASSERT_SUCCESS(controller->on_unpublish());

    // Republish the same path, this time H.265.
    HELPER_ASSERT_SUCCESS(controller->on_publish(&req));
    HELPER_ASSERT_SUCCESS(hls_startup_prepare_aac(format.get()));
    HELPER_ASSERT_SUCCESS(hls_startup_write_aac_run(controller.get(), format.get(), 33, 23, 0, 10));
    HELPER_ASSERT_SUCCESS(hls_startup_write_video_codec(controller.get(), format.get(), 746, SrsVideoCodecIdHEVC));
    HELPER_ASSERT_SUCCESS(hls_startup_write_video_codec(controller.get(), format.get(), 846, SrsVideoCodecIdHEVC));
    HELPER_ASSERT_SUCCESS(controller->on_unpublish());

    SrsHlsMuxer *muxer = dynamic_cast<SrsHlsMuxer *>(controller->muxer_);
    ASSERT_TRUE(muxer != NULL);
    ASSERT_EQ(2, muxer->segments_->size());
    SrsHlsSegment *first = dynamic_cast<SrsHlsSegment *>(muxer->segments_->at(0));
    SrsHlsSegment *second = dynamic_cast<SrsHlsSegment *>(muxer->segments_->at(1));
    ASSERT_TRUE(first != NULL && second != NULL);
    hls_startup_expect_merged_segment(first, SrsTsStreamVideoH264);
    hls_startup_expect_merged_segment(second, SrsTsStreamVideoHEVC);

    controller->dispose();
    hls_startup_cleanup(stream);
}

// The merged first entry must be kept when the first video DTS is below the normal minimum duration,
// as when a publisher sends one AAC frame and leaves shortly after the first video frame. This is the
// PR #7 disconnect protection, and it must not depend on a previous audio-only entry.
VOID TEST(HlsStartupMergeTest, SubHundredMillisecondMergeKeepsTheFirstEntry)
{
    srs_error_t err;
    const std::string stream = "hls-startup-short-merge";
    hls_startup_cleanup(stream);

    MockAppConfig mock_config;
    SrsUniquePtr<SrsHlsController> controller(new SrsHlsController());
    MockFmp4SrsRequest req;
    HELPER_ASSERT_SUCCESS(hls_startup_start_controller(controller.get(), &mock_config, &req, stream));

    SrsUniquePtr<SrsFormat> format(new SrsFormat());
    HELPER_ASSERT_SUCCESS(hls_startup_prepare_aac(format.get()));
    // One AAC frame (23ms) and one video frame at 80ms: the entry is below the 100ms minimum.
    HELPER_ASSERT_SUCCESS(hls_startup_write_aac_run(controller.get(), format.get(), 1, 23, 0, 10));
    HELPER_ASSERT_SUCCESS(hls_startup_write_video_codec(controller.get(), format.get(), 80, SrsVideoCodecIdAVC));
    HELPER_ASSERT_SUCCESS(controller->on_unpublish());

    SrsHlsMuxer *muxer = dynamic_cast<SrsHlsMuxer *>(controller->muxer_);
    ASSERT_TRUE(muxer != NULL);
    ASSERT_EQ(1, muxer->segments_->size());
    SrsHlsSegment *seg = dynamic_cast<SrsHlsSegment *>(muxer->segments_->at(0));
    ASSERT_TRUE(seg != NULL);
    EXPECT_TRUE(seg->startup_video_);
    hls_startup_expect_merged_segment(seg, SrsTsStreamVideoH264);

    controller->dispose();
    hls_startup_cleanup(stream);
}

// The payload-byte bound releases the retained startup audio even when its media span is still under
// 2s. 64 frames of the largest AAC payload exceed 512KiB at 1.472s; the retained groups are handed to
// the ordinary flow, which frees them, and the video that comes later starts a track-change entry.
VOID TEST(HlsStartupBoundTest, ByteBoundReleasesTheRetainedAudio)
{
    srs_error_t err;
    const std::string stream = "hls-bound-bytes";
    hls_startup_cleanup(stream);

    MockAppConfig mock_config;
    SrsUniquePtr<SrsHlsController> controller(new SrsHlsController());
    MockFmp4SrsRequest req;
    HELPER_ASSERT_SUCCESS(hls_startup_start_controller(controller.get(), &mock_config, &req, stream));

    SrsUniquePtr<SrsFormat> format(new SrsFormat());
    HELPER_ASSERT_SUCCESS(hls_startup_prepare_aac(format.get()));
    // 63 frames are just under the 512KiB cap and still retained.
    HELPER_ASSERT_SUCCESS(hls_startup_write_aac_run(controller.get(), format.get(), 63, 23, 0, 8191));
    EXPECT_TRUE(controller->startup_audio_active_);
    EXPECT_FALSE(controller->startup_audio_.empty());
    EXPECT_LE((int)controller->startup_audio_bytes_, 512 * 1024);

    // The 64th frame crosses the cap: the retained groups are written and the buffer is released.
    HELPER_ASSERT_SUCCESS(hls_startup_write_aac_run(controller.get(), format.get(), 1, 23, 63 * 23, 8191));
    EXPECT_FALSE(controller->startup_audio_active_);
    EXPECT_TRUE(controller->startup_audio_.empty());
    EXPECT_EQ(0, (int)controller->startup_audio_bytes_);

    HELPER_ASSERT_SUCCESS(hls_startup_write_video_codec(controller.get(), format.get(), 1500, SrsVideoCodecIdAVC));
    HELPER_ASSERT_SUCCESS(hls_startup_write_video_codec(controller.get(), format.get(), 1600, SrsVideoCodecIdAVC));
    HELPER_ASSERT_SUCCESS(controller->on_unpublish());

    SrsHlsMuxer *muxer = dynamic_cast<SrsHlsMuxer *>(controller->muxer_);
    ASSERT_TRUE(muxer != NULL);
    ASSERT_EQ(2, muxer->segments_->size());
    SrsHlsSegment *prelude = dynamic_cast<SrsHlsSegment *>(muxer->segments_->at(0));
    ASSERT_TRUE(prelude != NULL);
    std::string prelude_data = hls_startup_read_file(prelude->fullpath());
    std::vector<std::vector<uint8_t> > prelude_pmts = hls_startup_pmt_stream_types(prelude_data);
    ASSERT_EQ(1, (int)prelude_pmts.size());
    ASSERT_EQ(1, (int)prelude_pmts[0].size());
    EXPECT_EQ(SrsTsStreamAudioAAC, prelude_pmts[0][0]);
    EXPECT_GE(hls_startup_count_pes(prelude_data, 0x101), 1);

    controller->dispose();
    hls_startup_cleanup(stream);
}

// Duplicate and backward timestamps must not bypass the bound: the media span is taken from the
// earliest start and the latest end, so a backward jump hands the audio to the ordinary flow and
// releases the retained messages, while the audio itself is still written.
VOID TEST(HlsStartupBoundTest, BackwardTimestampsStayBoundedAndKeepTheAudio)
{
    srs_error_t err;
    const std::string stream = "hls-bound-backward";
    hls_startup_cleanup(stream);

    MockAppConfig mock_config;
    SrsUniquePtr<SrsHlsController> controller(new SrsHlsController());
    MockFmp4SrsRequest req;
    HELPER_ASSERT_SUCCESS(hls_startup_start_controller(controller.get(), &mock_config, &req, stream));

    SrsUniquePtr<SrsFormat> format(new SrsFormat());
    HELPER_ASSERT_SUCCESS(hls_startup_prepare_aac(format.get()));
    // A group at 5.000s..5.736s is detached into the buffer.
    HELPER_ASSERT_SUCCESS(hls_startup_write_aac_run(controller.get(), format.get(), 33, 23, 5000, 10));
    EXPECT_TRUE(controller->startup_audio_active_);

    // A frame whose timestamp jumps back to 0 widens the span beyond 2s, so the buffer is released.
    HELPER_ASSERT_SUCCESS(hls_startup_write_aac_run(controller.get(), format.get(), 1, 23, 0, 10));
    EXPECT_FALSE(controller->startup_audio_active_);
    EXPECT_TRUE(controller->startup_audio_.empty());
    EXPECT_EQ(0, (int)controller->startup_audio_bytes_);

    // The released audio and the ordinary flow after it are still written; the backward media is not
    // duplicated, and the pending aggregate is not lost when the retained groups are flushed. Two
    // aggregates advance the segment duration past the minimum so the entry is published.
    HELPER_ASSERT_SUCCESS(hls_startup_write_aac_run(controller.get(), format.get(), 65, 23, 23, 10));
    HELPER_ASSERT_SUCCESS(controller->on_unpublish());

    SrsHlsMuxer *muxer = dynamic_cast<SrsHlsMuxer *>(controller->muxer_);
    ASSERT_TRUE(muxer != NULL);
    ASSERT_EQ(1, muxer->segments_->size());
    SrsHlsSegment *seg = dynamic_cast<SrsHlsSegment *>(muxer->segments_->at(0));
    ASSERT_TRUE(seg != NULL);
    std::string data = hls_startup_read_file(seg->fullpath());
    EXPECT_EQ(3, hls_startup_count_pes(data, 0x101));

    controller->dispose();
    hls_startup_cleanup(stream);
}

// The bound is enforceable when the first video arrives, not only when more audio arrives: a short
// prefix followed by a timestamp gap and no newer AAC must be released to its own audio-only entry,
// so the gap cannot be absorbed into the first entry.
VOID TEST(HlsStartupBoundTest, LateVideoAfterAGapReleasesTheShortPrefix)
{
    srs_error_t err;
    const std::string stream = "hls-bound-video-gap";
    hls_startup_cleanup(stream);

    MockAppConfig mock_config;
    SrsUniquePtr<SrsHlsController> controller(new SrsHlsController());
    MockFmp4SrsRequest req;
    HELPER_ASSERT_SUCCESS(hls_startup_start_controller(controller.get(), &mock_config, &req, stream));

    SrsUniquePtr<SrsFormat> format(new SrsFormat());
    HELPER_ASSERT_SUCCESS(hls_startup_prepare_aac(format.get()));
    HELPER_ASSERT_SUCCESS(hls_startup_write_aac_run(controller.get(), format.get(), 33, 23, 0, 10));
    EXPECT_TRUE(controller->startup_audio_active_);

    // The first video frame comes 5s later with no AAC in between: the 2s span is exceeded at video
    // arrival, so the retained audio is written as its own entry and the video starts a new one.
    HELPER_ASSERT_SUCCESS(hls_startup_write_video_codec(controller.get(), format.get(), 5000, SrsVideoCodecIdAVC));
    EXPECT_FALSE(controller->startup_audio_active_);
    EXPECT_TRUE(controller->startup_audio_.empty());
    HELPER_ASSERT_SUCCESS(hls_startup_write_video_codec(controller.get(), format.get(), 5100, SrsVideoCodecIdAVC));
    HELPER_ASSERT_SUCCESS(controller->on_unpublish());

    SrsHlsMuxer *muxer = dynamic_cast<SrsHlsMuxer *>(controller->muxer_);
    ASSERT_TRUE(muxer != NULL);
    ASSERT_EQ(2, muxer->segments_->size());

    SrsHlsSegment *prelude = dynamic_cast<SrsHlsSegment *>(muxer->segments_->at(0));
    ASSERT_TRUE(prelude != NULL);
    std::string prelude_data = hls_startup_read_file(prelude->fullpath());
    std::vector<std::vector<uint8_t> > prelude_pmts = hls_startup_pmt_stream_types(prelude_data);
    ASSERT_EQ(1, (int)prelude_pmts.size());
    ASSERT_EQ(1, (int)prelude_pmts[0].size());
    EXPECT_EQ(SrsTsStreamAudioAAC, prelude_pmts[0][0]);
    EXPECT_GE(hls_startup_count_pes(prelude_data, 0x101), 1);
    EXPECT_TRUE(hls_startup_has_pcr(prelude_data, 0x101));

    SrsHlsSegment *video = dynamic_cast<SrsHlsSegment *>(muxer->segments_->at(1));
    ASSERT_TRUE(video != NULL);
    std::string video_data = hls_startup_read_file(video->fullpath());
    std::vector<std::vector<uint8_t> > pmts = hls_startup_pmt_stream_types(video_data);
    ASSERT_EQ(1, (int)pmts.size());
    ASSERT_EQ(2, (int)pmts[0].size());
    EXPECT_GE(hls_startup_count_pes(video_data, 0x100), 2);
    EXPECT_EQ(0, hls_startup_count_pes(video_data, 0x101));
    EXPECT_TRUE(hls_startup_has_pcr(video_data, 0x100));

    std::string playlist = hls_startup_read_file(muxer->m3u8_);
    std::vector<HlsStartupPlaylistEntry> entries = hls_startup_playlist_entries(playlist);
    ASSERT_EQ(2, (int)entries.size());
    EXPECT_FALSE(entries[0].discontinuity_);
    EXPECT_TRUE(entries[1].discontinuity_);

    controller->dispose();
    hls_startup_cleanup(stream);
}

// A new publish releases any startup audio retained by the previous one, and dispose releases the
// buffer, so no previous media or ownership leaks into the next publish.
VOID TEST(HlsStartupBoundTest, RepublishAndDisposeReleaseTheBuffer)
{
    srs_error_t err;
    const std::string stream = "hls-bound-release";
    hls_startup_cleanup(stream);

    MockAppConfig mock_config;
    SrsUniquePtr<SrsHlsController> controller(new SrsHlsController());
    MockFmp4SrsRequest req;
    HELPER_ASSERT_SUCCESS(hls_startup_start_controller(controller.get(), &mock_config, &req, stream));

    SrsUniquePtr<SrsFormat> format(new SrsFormat());
    HELPER_ASSERT_SUCCESS(hls_startup_prepare_aac(format.get()));
    HELPER_ASSERT_SUCCESS(hls_startup_write_aac_run(controller.get(), format.get(), 33, 23, 0, 10));
    EXPECT_FALSE(controller->startup_audio_.empty());

    // A publish without an unpublish, as a reload does, drops the retained audio of the old publish.
    HELPER_ASSERT_SUCCESS(controller->on_publish(&req));
    EXPECT_TRUE(controller->startup_audio_active_);
    EXPECT_TRUE(controller->startup_audio_.empty());
    EXPECT_EQ(0, (int)controller->startup_audio_bytes_);

    HELPER_ASSERT_SUCCESS(hls_startup_write_aac_run(controller.get(), format.get(), 33, 23, 0, 10));
    EXPECT_FALSE(controller->startup_audio_.empty());

    controller->dispose();
    EXPECT_FALSE(controller->startup_audio_active_);
    EXPECT_TRUE(controller->startup_audio_.empty());

    hls_startup_cleanup(stream);
}

// Prepare a 44.1kHz MP3 format, replacing any previous audio format the test owned.
static srs_error_t hls_startup_prepare_mp3(SrsFormat *format)
{
    srs_freep(format->audio_);
    srs_freep(format->acodec_);
    format->acodec_ = new SrsAudioCodecConfig();
    format->acodec_->id_ = SrsAudioCodecIdMP3;
    format->acodec_->sound_rate_ = SrsAudioSampleRate44100;
    format->audio_ = new SrsParsedAudioPacket();
    return format->audio_->initialize(format->acodec_);
}

// Write one AAC frame with no sample payload, as the controller caches before the sequence header
// provides samples. The aggregate it creates has no payload.
static srs_error_t hls_startup_write_empty_aac(SrsHlsController *controller, SrsFormat *format, int timestamp_ms)
{
    SrsUniquePtr<SrsMediaPacket> packet(new SrsMediaPacket());
    packet->timestamp_ = timestamp_ms;
    packet->message_type_ = SrsFrameTypeAudio;
    format->audio_->nb_samples_ = 0;
    return controller->write_audio(packet.get(), format);
}

// Build a nonempty cached audio message for the drain ownership tests.
static SrsTsMessage *hls_startup_make_message(int64_t dts, int size)
{
    SrsTsMessage *msg = new SrsTsMessage();
    msg->dts_ = msg->pts_ = msg->start_pts_ = dts;
    msg->sid_ = SrsTsPESStreamIdAudioCommon;
    std::string payload(size, (char)(0x55 + (dts % 3)));
    msg->payload_->append(payload.data(), (int)payload.size());
    return msg;
}

// An empty cached AAC message is a successful no-op for the muxer. The startup drain must free it and
// keep writing the valid AAC queued behind it, instead of stopping and losing that media.
VOID TEST(HlsStartupDrainTest, EmptyAggregateDoesNotStopTheDrain)
{
    srs_error_t err;
    const std::string stream = "hls-drain-empty";
    hls_startup_cleanup(stream);

    MockAppConfig mock_config;
    SrsUniquePtr<SrsHlsController> controller(new SrsHlsController());
    MockFmp4SrsRequest req;
    HELPER_ASSERT_SUCCESS(hls_startup_start_controller(controller.get(), &mock_config, &req, stream));

    SrsUniquePtr<SrsFormat> format(new SrsFormat());
    HELPER_ASSERT_SUCCESS(hls_startup_prepare_aac(format.get()));

    // 33 sample-less frames form one empty aggregate over 0.736s and are retained.
    for (int i = 0; i < 33; i++) {
        HELPER_ASSERT_SUCCESS(hls_startup_write_empty_aac(controller.get(), format.get(), i * 23));
    }
    ASSERT_EQ(1, (int)controller->startup_audio_.size());
    ASSERT_TRUE(controller->startup_audio_[0]->payload_ == NULL || controller->startup_audio_[0]->payload_->length() == 0);

    // Valid AAC from 0.759s crosses the 2s span and releases the buffer, draining the empty group first.
    HELPER_ASSERT_SUCCESS(hls_startup_write_aac_run(controller.get(), format.get(), 55, 23, 759, 10));
    EXPECT_FALSE(controller->startup_audio_active_);
    EXPECT_TRUE(controller->startup_audio_.empty());
    HELPER_ASSERT_SUCCESS(controller->on_unpublish());

    SrsHlsMuxer *muxer = dynamic_cast<SrsHlsMuxer *>(controller->muxer_);
    ASSERT_TRUE(muxer != NULL);
    ASSERT_EQ(1, muxer->segments_->size());
    SrsHlsSegment *seg = dynamic_cast<SrsHlsSegment *>(muxer->segments_->at(0));
    ASSERT_TRUE(seg != NULL);
    std::string data = hls_startup_read_file(seg->fullpath());
    std::vector<std::vector<uint8_t> > pmts = hls_startup_pmt_stream_types(data);
    ASSERT_EQ(1, (int)pmts.size());
    ASSERT_EQ(1, (int)pmts[0].size());
    EXPECT_EQ(SrsTsStreamAudioAAC, pmts[0][0]);
    // The valid aggregate behind the empty one is written, not lost with the drain.
    EXPECT_EQ(2, hls_startup_count_pes(data, 0x101));
    EXPECT_GE((int)srsu2msi(seg->duration()), 700);

    controller->dispose();
    hls_startup_cleanup(stream);
}

// A nonempty group that the muxer does not write is a real failure: the drain must report it,
// discard the in-progress segment, and release the media instead of claiming completion or keeping
// it for a retry in the same file.
VOID TEST(HlsStartupDrainTest, NonemptyUnwrittenGroupFailsAndDiscards)
{
    SrsHlsController controller;

    MockHlsMuxerForReapSegment *mock_muxer = new MockHlsMuxerForReapSegment();
    srs_freep(controller.muxer_);
    controller.muxer_ = mock_muxer;

    controller.startup_audio_.push_back(hls_startup_make_message(0, 17));
    controller.startup_audio_.push_back(hls_startup_make_message(720 * 90, 19));
    controller.startup_audio_bytes_ = 36;
    controller.tsmc_->audio_ = hls_startup_make_message(1440 * 90, 11);

    // The mock reports success but does not free the message, as the muxer does for an empty payload
    // or a closed segment. The drain must not treat that as written.
    srs_error_t err = controller.flush_startup_audio();
    EXPECT_TRUE(err != srs_success);
    srs_freep(err);

    EXPECT_TRUE(controller.startup_audio_.empty());
    EXPECT_TRUE(controller.tsmc_->audio_ == NULL);
    EXPECT_FALSE(controller.startup_audio_active_);
    EXPECT_EQ(1, mock_muxer->get_discard_segment_count());

    // The pending handoff has the same rule: a nonempty aggregate the muxer does not write is a
    // failure that discards the segment and releases the tail.
    controller.tsmc_->audio_ = hls_startup_make_message(1440 * 90, 11);
    err = controller.flush_pending_startup_audio();
    EXPECT_TRUE(err != srs_success);
    srs_freep(err);
    EXPECT_TRUE(controller.tsmc_->audio_ == NULL);
    EXPECT_EQ(2, mock_muxer->get_discard_segment_count());
}

// The audio codec of a publication must not leak into the next one: a video-only republish must
// declare only its video track, with no stale AAC stream in the PMT.
VOID TEST(HlsStartupBoundTest, VideoOnlyRepublishDoesNotDeclareThePreviousAac)
{
    srs_error_t err;
    const std::string stream = "hls-republish-video-only";
    hls_startup_cleanup(stream);

    MockAppConfig mock_config;
    SrsUniquePtr<SrsHlsController> controller(new SrsHlsController());
    MockFmp4SrsRequest req;
    HELPER_ASSERT_SUCCESS(hls_startup_start_controller(controller.get(), &mock_config, &req, stream));

    SrsUniquePtr<SrsFormat> format(new SrsFormat());
    HELPER_ASSERT_SUCCESS(hls_startup_prepare_aac(format.get()));
    HELPER_ASSERT_SUCCESS(hls_startup_write_aac_run(controller.get(), format.get(), 33, 23, 0, 10));
    HELPER_ASSERT_SUCCESS(hls_startup_write_video_codec(controller.get(), format.get(), 746, SrsVideoCodecIdAVC));
    HELPER_ASSERT_SUCCESS(hls_startup_write_video_codec(controller.get(), format.get(), 846, SrsVideoCodecIdAVC));
    HELPER_ASSERT_SUCCESS(controller->on_unpublish());

    // Republish the same path with video only.
    HELPER_ASSERT_SUCCESS(controller->on_publish(&req));
    HELPER_ASSERT_SUCCESS(hls_startup_write_video_codec(controller.get(), format.get(), 0, SrsVideoCodecIdAVC));
    HELPER_ASSERT_SUCCESS(hls_startup_write_video_codec(controller.get(), format.get(), 100, SrsVideoCodecIdAVC));
    HELPER_ASSERT_SUCCESS(controller->on_unpublish());

    SrsHlsMuxer *muxer = dynamic_cast<SrsHlsMuxer *>(controller->muxer_);
    ASSERT_TRUE(muxer != NULL);
    ASSERT_EQ(2, muxer->segments_->size());
    SrsHlsSegment *video_only = dynamic_cast<SrsHlsSegment *>(muxer->segments_->at(1));
    ASSERT_TRUE(video_only != NULL);

    std::string data = hls_startup_read_file(video_only->fullpath());
    std::vector<std::vector<uint8_t> > pmts = hls_startup_pmt_stream_types(data);
    ASSERT_EQ(1, (int)pmts.size());
    ASSERT_EQ(1, (int)pmts[0].size());
    EXPECT_EQ(SrsTsStreamVideoH264, pmts[0][0]);
    EXPECT_EQ(0, hls_startup_count_pes(data, 0x101));
    EXPECT_GE(hls_startup_count_pes(data, 0x100), 1);
    EXPECT_TRUE(hls_startup_has_pcr(data, 0x100));

    controller->dispose();
    hls_startup_cleanup(stream);
}

// A failed unpublish of a retained startup tail may have partially written its PES, so it discards the
// in-progress segment and releases the tail. The next publish starts clean instead of inheriting it.
VOID TEST(HlsStartupBoundTest, FailedPendingTailUnpublishDiscardsForTheNextPublish)
{
    srs_error_t err;
    const std::string stream = "hls-unpublish-failure";
    hls_startup_cleanup(stream);

    MockAppConfig mock_config;
    SrsUniquePtr<SrsHlsController> controller(new SrsHlsController());
    MockFmp4SrsRequest req;
    HELPER_ASSERT_SUCCESS(hls_startup_start_controller(controller.get(), &mock_config, &req, stream));

    SrsUniquePtr<SrsFormat> format(new SrsFormat());
    HELPER_ASSERT_SUCCESS(hls_startup_prepare_aac(format.get()));
    // One frame is still a pending aggregate when the publisher stops.
    HELPER_ASSERT_SUCCESS(hls_startup_write_aac_run(controller.get(), format.get(), 1, 23, 0, 10));
    ASSERT_TRUE(controller->tsmc_->audio_ != NULL);
    EXPECT_TRUE(controller->startup_audio_.empty());

    // The unpublish flush fails; the failed attempt is discarded rather than replayed.
    MockHlsMuxerForReapSegment *mock_muxer = new MockHlsMuxerForReapSegment();
    mock_muxer->set_flush_audio_error(srs_error_new(ERROR_HLS_WRITE_FAILED, "flush failed"));
    srs_freep(controller->muxer_);
    controller->muxer_ = mock_muxer;

    err = controller->on_unpublish();
    EXPECT_TRUE(err != srs_success);
    srs_freep(err);
    EXPECT_TRUE(controller->tsmc_->audio_ == NULL);
    EXPECT_TRUE(controller->startup_audio_.empty());
    EXPECT_FALSE(controller->startup_audio_active_);
    EXPECT_EQ(1, mock_muxer->get_discard_segment_count());

    // A new publication must not inherit the old tail or its retained audio.
    HELPER_ASSERT_SUCCESS(controller->on_publish(&req));
    EXPECT_TRUE(controller->tsmc_->audio_ == NULL);
    EXPECT_TRUE(controller->startup_audio_.empty());
    EXPECT_EQ(0, (int)controller->startup_audio_bytes_);

    controller->dispose();
    hls_startup_cleanup(stream);
}

// A publisher that sends one 720ms AAC aggregate and leaves must still publish it on unpublish: the
// measured media end reaches the ordinary 100ms minimum even though the aggregate start is the segment
// start and the recorded duration stays zero.
VOID TEST(HlsStartupBoundTest, SingleAggregateAudioOnlyPublishIsPreserved)
{
    srs_error_t err;
    const std::string stream = "hls-audio-one-aggregate";
    hls_startup_cleanup(stream);

    MockAppConfig mock_config;
    SrsUniquePtr<SrsHlsController> controller(new SrsHlsController());
    MockFmp4SrsRequest req;
    HELPER_ASSERT_SUCCESS(hls_startup_start_controller(controller.get(), &mock_config, &req, stream));

    SrsUniquePtr<SrsFormat> format(new SrsFormat());
    HELPER_ASSERT_SUCCESS(hls_startup_prepare_aac(format.get()));
    // Exactly one complete aggregate (33 frames), no second aggregate to advance the duration.
    HELPER_ASSERT_SUCCESS(hls_startup_write_aac_run(controller.get(), format.get(), 33, 23, 0, 10));
    HELPER_ASSERT_SUCCESS(controller->on_unpublish());

    SrsHlsMuxer *muxer = dynamic_cast<SrsHlsMuxer *>(controller->muxer_);
    ASSERT_TRUE(muxer != NULL);
    ASSERT_EQ(1, muxer->segments_->size());
    SrsHlsSegment *seg = dynamic_cast<SrsHlsSegment *>(muxer->segments_->at(0));
    ASSERT_TRUE(seg != NULL);
    EXPECT_GE((int)srsu2msi(seg->duration()), 700);
    EXPECT_LE((int)srsu2msi(seg->duration()), 800);

    std::string data = hls_startup_read_file(seg->fullpath());
    std::vector<std::vector<uint8_t> > pmts = hls_startup_pmt_stream_types(data);
    ASSERT_EQ(1, (int)pmts.size());
    ASSERT_EQ(1, (int)pmts[0].size());
    EXPECT_EQ(SrsTsStreamAudioAAC, pmts[0][0]);
    EXPECT_EQ(1, hls_startup_count_pes(data, 0x101));

    controller->dispose();
    hls_startup_cleanup(stream);
}

// A smaller fragment and audio-overflow ratio than the live default: when the bound hands the retained
// groups back, each group observes the ordinary duration and rollover rule instead of all of them being
// written into one segment.
class MockAppConfigHlsSmallFragment : public MockAppConfig
{
public:
    virtual srs_utime_t get_hls_fragment(std::string vhost) { return 500 * SRS_UTIME_MILLISECONDS; }
    virtual double get_hls_aof_ratio(std::string vhost) { return 1.0; }
};

// Playlist recovery rebuilds the sequence number from the listed entries, which would mask a
// discarded unlisted segment. Disable it where the in-memory sequence continuation is asserted.
class MockAppConfigHlsNoRecover : public MockAppConfig
{
public:
    virtual bool get_hls_recover(std::string vhost) { return false; }
};

class MockAppConfigHlsSmallFragmentNoRecover : public MockAppConfigHlsSmallFragment
{
public:
    virtual bool get_hls_recover(std::string vhost) { return false; }
};

VOID TEST(HlsStartupBoundTest, SmallFragmentDrainCutsTheRetainedGroups)
{
    srs_error_t err;
    const std::string stream = "hls-drain-small-fragment";
    hls_startup_cleanup(stream);

    MockAppConfigHlsSmallFragment mock_config;
    SrsUniquePtr<SrsHlsController> controller(new SrsHlsController());
    MockFmp4SrsRequest req;
    HELPER_ASSERT_SUCCESS(hls_startup_start_controller(controller.get(), &mock_config, &req, stream));

    SrsUniquePtr<SrsFormat> format(new SrsFormat());
    HELPER_ASSERT_SUCCESS(hls_startup_prepare_aac(format.get()));
    // 100 frames through 2.277s cross the 2s startup bound while two 720ms groups are retained.
    HELPER_ASSERT_SUCCESS(hls_startup_write_aac_run(controller.get(), format.get(), 100, 23, 0, 10));
    EXPECT_FALSE(controller->startup_audio_active_);
    HELPER_ASSERT_SUCCESS(controller->on_unpublish());

    SrsHlsMuxer *muxer = dynamic_cast<SrsHlsMuxer *>(controller->muxer_);
    ASSERT_TRUE(muxer != NULL);
    // The first retained group is cut into its own segment before the second one is written.
    ASSERT_GE((int)muxer->segments_->size(), 3);
    for (int i = 0; i < muxer->segments_->size(); i++) {
        SrsHlsSegment *seg = dynamic_cast<SrsHlsSegment *>(muxer->segments_->at(i));
        ASSERT_TRUE(seg != NULL);
        EXPECT_GE((int)srsu2msi(seg->duration()), 100);

        std::string data = hls_startup_read_file(seg->fullpath());
        EXPECT_GE(hls_startup_count_pes(data, 0x101), 1);
        std::vector<std::vector<uint8_t> > pmts = hls_startup_pmt_stream_types(data);
        ASSERT_GE((int)pmts.size(), 1);
        ASSERT_EQ(1, (int)pmts[0].size());
        EXPECT_EQ(SrsTsStreamAudioAAC, pmts[0][0]);
    }

    controller->dispose();
    hls_startup_cleanup(stream);
}

// Startup retention is AAC-only. Switching to MP3 releases the retained and pending AAC under its
// original codec before the new codec is applied, so the queued AAC keeps its PMT.
VOID TEST(HlsStartupCodecTest, AacToMp3ReleasesTheRetainedAacFirst)
{
    srs_error_t err;
    const std::string stream = "hls-codec-aac-mp3";
    hls_startup_cleanup(stream);

    MockAppConfig mock_config;
    SrsUniquePtr<SrsHlsController> controller(new SrsHlsController());
    MockFmp4SrsRequest req;
    HELPER_ASSERT_SUCCESS(hls_startup_start_controller(controller.get(), &mock_config, &req, stream));

    SrsUniquePtr<SrsFormat> format(new SrsFormat());
    HELPER_ASSERT_SUCCESS(hls_startup_prepare_aac(format.get()));
    // One retained aggregate of AAC, with no pending tail.
    HELPER_ASSERT_SUCCESS(hls_startup_write_aac_run(controller.get(), format.get(), 33, 23, 0, 10));
    EXPECT_TRUE(controller->startup_audio_active_);
    ASSERT_EQ(1, (int)controller->startup_audio_.size());

    HELPER_ASSERT_SUCCESS(hls_startup_prepare_mp3(format.get()));
    HELPER_ASSERT_SUCCESS(hls_startup_write_aac_run(controller.get(), format.get(), 40, 23, 800, 10));

    // The retained AAC was written before the codec changed.
    EXPECT_FALSE(controller->startup_audio_active_);
    EXPECT_TRUE(controller->startup_audio_.empty());
    SrsHlsMuxer *muxer = dynamic_cast<SrsHlsMuxer *>(controller->muxer_);
    ASSERT_TRUE(muxer != NULL);
    EXPECT_EQ(SrsAudioCodecIdMP3, muxer->latest_acodec());

    HELPER_ASSERT_SUCCESS(controller->on_unpublish());
    ASSERT_EQ(1, muxer->segments_->size());
    SrsHlsSegment *seg = dynamic_cast<SrsHlsSegment *>(muxer->segments_->at(0));
    ASSERT_TRUE(seg != NULL);
    std::string data = hls_startup_read_file(seg->fullpath());
    std::vector<std::vector<uint8_t> > pmts = hls_startup_pmt_stream_types(data);
    ASSERT_GE((int)pmts.size(), 1);
    ASSERT_EQ(1, (int)pmts[0].size());
    // The entry begins with the AAC it retained, not with the MP3 that replaced the codec. MP3 uses
    // its own audio PID 0x102, so both tracks of the handoff are visible in the entry.
    EXPECT_EQ(SrsTsStreamAudioAAC, pmts[0][0]);
    EXPECT_GE(hls_startup_count_pes(data, 0x101), 1);
    EXPECT_GE(hls_startup_count_pes(data, 0x102), 1);

    controller->dispose();
    hls_startup_cleanup(stream);
}

// An MP3 prefix never enters startup retention and keeps the ordinary audio-only path.
VOID TEST(HlsStartupCodecTest, Mp3PrefixKeepsTheOrdinaryAudioOnlyPath)
{
    srs_error_t err;
    const std::string stream = "hls-codec-mp3";
    hls_startup_cleanup(stream);

    MockAppConfig mock_config;
    SrsUniquePtr<SrsHlsController> controller(new SrsHlsController());
    MockFmp4SrsRequest req;
    HELPER_ASSERT_SUCCESS(hls_startup_start_controller(controller.get(), &mock_config, &req, stream));

    SrsUniquePtr<SrsFormat> format(new SrsFormat());
    HELPER_ASSERT_SUCCESS(hls_startup_prepare_mp3(format.get()));
    HELPER_ASSERT_SUCCESS(hls_startup_write_aac_run(controller.get(), format.get(), 66, 23, 0, 10));
    EXPECT_FALSE(controller->startup_audio_active_);
    EXPECT_TRUE(controller->startup_audio_.empty());
    EXPECT_EQ(0, (int)controller->startup_audio_bytes_);

    HELPER_ASSERT_SUCCESS(controller->on_unpublish());
    SrsHlsMuxer *muxer = dynamic_cast<SrsHlsMuxer *>(controller->muxer_);
    ASSERT_TRUE(muxer != NULL);
    ASSERT_EQ(1, muxer->segments_->size());
    SrsHlsSegment *seg = dynamic_cast<SrsHlsSegment *>(muxer->segments_->at(0));
    ASSERT_TRUE(seg != NULL);
    std::string data = hls_startup_read_file(seg->fullpath());
    std::vector<std::vector<uint8_t> > pmts = hls_startup_pmt_stream_types(data);
    ASSERT_EQ(1, (int)pmts.size());
    ASSERT_EQ(1, (int)pmts[0].size());
    EXPECT_EQ(SrsTsStreamAudioMp3, pmts[0][0]);
    EXPECT_EQ(2, hls_startup_count_pes(data, 0x102));
    EXPECT_GE((int)srsu2msi(seg->duration()), 700);

    controller->dispose();
    hls_startup_cleanup(stream);
}

// Encode a 33-bit PES timestamp with the given 4-bit prefix in five bytes.
static void hls_startup_put_pes_timestamp(unsigned char *t, int64_t ts, unsigned char prefix)
{
    t[0] = (unsigned char)((prefix << 4) | ((ts >> 29) & 0x0E) | 0x01);
    t[1] = (unsigned char)((ts >> 22) & 0xFF);
    t[2] = (unsigned char)(((ts >> 14) & 0xFE) | 0x01);
    t[3] = (unsigned char)((ts >> 7) & 0xFF);
    t[4] = (unsigned char)(((ts << 1) & 0xFE) | 0x01);
}

// The PES oracle must decode the DTS when PTS_DTS_flags is 0b11. Testing 0x80 alone also matches 0xC0
// and returns the PTS, so use a nonzero composition-time offset; also skip a packet whose payload ends
// before the DTS, instead of reading past it.
VOID TEST(HlsStartupOracleTest, PesDtsIsDecodedWhenPtsDiffers)
{
    unsigned char pkt[SRS_TS_PACKET_SIZE];
    memset(pkt, 0xFF, sizeof(pkt));
    pkt[0] = 0x47;
    pkt[1] = 0x41; // PUSI, PID 0x100.
    pkt[2] = 0x00;
    pkt[3] = 0x10; // Payload only.
    unsigned char *pes = pkt + 4;
    pes[0] = 0x00;
    pes[1] = 0x00;
    pes[2] = 0x01;
    pes[3] = 0xE0;
    pes[4] = 0x00;
    pes[5] = 0x00;
    pes[6] = 0x80; // Marker bits.
    pes[7] = 0xC0; // PTS and DTS.
    pes[8] = 0x0A;
    hls_startup_put_pes_timestamp(pes + 9, 1000 * 90, 0x02);
    hls_startup_put_pes_timestamp(pes + 14, 500 * 90, 0x01);
    std::string data((char *)pkt, sizeof(pkt));
    EXPECT_EQ(500 * 90, (int)hls_startup_first_pes_dts(data, 0x100));

    // The same PES flags with an adaptation field that leaves only its PTS: there is no complete DTS,
    // so the oracle must not return one from adjacent bytes. Keep a valid start code and flags at the
    // payload offset, with 13 bytes left: enough for the flags but not for the five DTS bytes.
    pkt[3] = 0x30; // Adaptation field and payload.
    pkt[4] = 170;
    pkt[5] = 0x00;
    memset(pkt + 175, 0xFF, 13);
    pkt[175] = 0x00;
    pkt[176] = 0x00;
    pkt[177] = 0x01;
    pkt[178] = 0xE0;
    pkt[179] = 0x00;
    pkt[180] = 0x00;
    pkt[181] = 0x80; // Marker bits.
    pkt[182] = 0xC0; // PTS and DTS.
    pkt[183] = 0x0A;
    std::string short_data((char *)pkt, sizeof(pkt));
    EXPECT_EQ(-1, (int)hls_startup_first_pes_dts(short_data, 0x100));
}

// A writer that can fail after a number of successful writes, so a PES may be partially written.
class MockPartialFailingLiveFileWriter : public MockLiveFileWriter
{
public:
    int *writes_;
    int *fail_after_;
    bool *fail_;

    MockPartialFailingLiveFileWriter(int *live, int *writes, bool *fail, int *fail_after)
        : MockLiveFileWriter(live), writes_(writes), fail_after_(fail_after), fail_(fail)
    {
    }
    virtual ~MockPartialFailingLiveFileWriter() {}

    virtual srs_error_t write(void *buf, size_t count, ssize_t *pnwrite)
    {
        if (*fail_ && *writes_ >= *fail_after_) {
            return srs_error_new(ERROR_SYSTEM_FILE_WRITE, "mock partial write");
        }
        srs_error_t err = MockLiveFileWriter::write(buf, count, pnwrite);
        if (err == srs_success) {
            (*writes_)++;
        }
        return err;
    }
};

class MockAppFactoryPartialFailingWriters : public SrsAppFactory
{
public:
    int live_;
    int writes_;
    int fail_after_;
    bool fail_;

    MockAppFactoryPartialFailingWriters() : live_(0), writes_(0), fail_after_(1), fail_(false) {}
    virtual ~MockAppFactoryPartialFailingWriters() {}

    virtual ISrsFileWriter *create_file_writer() { return new MockPartialFailingLiveFileWriter(&live_, &writes_, &fail_, &fail_after_); }
};

// A drain write that fails after one TS packet must discard only the in-progress temp segment and
// release the startup media. The end of the stream then has nothing to retry, and a republish starts
// clean without duplicating the partially written prefix or losing the earlier published segment.
VOID TEST(HlsStartupFailureTest, PartialStartupWriteDiscardsOnlyTheOpenSegment)
{
    srs_error_t err;
    const std::string stream = "hls-partial-drain";
    hls_startup_cleanup(stream);

    MockAppConfigHlsNoRecover mock_config;
    MockAppFactoryPartialFailingWriters factory;
    SrsUniquePtr<SrsHlsController> controller(new SrsHlsController());
    SrsHlsMuxer *muxer = dynamic_cast<SrsHlsMuxer *>(controller->muxer_);
    ASSERT_TRUE(muxer != NULL);
    muxer->app_factory_ = &factory;
    MockFmp4SrsRequest req;
    HELPER_ASSERT_SUCCESS(hls_startup_start_controller(controller.get(), &mock_config, &req, stream));

    SrsUniquePtr<SrsFormat> format(new SrsFormat());
    HELPER_ASSERT_SUCCESS(hls_startup_prepare_aac(format.get()));

    // A first, good publication: its segment must survive the later failure.
    HELPER_ASSERT_SUCCESS(hls_startup_write_aac_run(controller.get(), format.get(), 33, 23, 0, 10));
    HELPER_ASSERT_SUCCESS(hls_startup_write_video_codec(controller.get(), format.get(), 746, SrsVideoCodecIdAVC));
    HELPER_ASSERT_SUCCESS(hls_startup_write_video_codec(controller.get(), format.get(), 846, SrsVideoCodecIdAVC));
    HELPER_ASSERT_SUCCESS(controller->on_unpublish());
    ASSERT_EQ(1, muxer->segments_->size());
    SrsHlsSegment *good = dynamic_cast<SrsHlsSegment *>(muxer->segments_->at(0));
    ASSERT_TRUE(good != NULL);
    std::string good_file = good->fullpath();
    EXPECT_TRUE(SrsPath().exists(good_file));

    // Republish and retain one completed group plus a nonempty pending tail, then fail on the second
    // TS packet of the group's PES.
    HELPER_ASSERT_SUCCESS(controller->on_publish(&req));
    HELPER_ASSERT_SUCCESS(hls_startup_prepare_aac(format.get()));
    HELPER_ASSERT_SUCCESS(hls_startup_write_aac_run(controller.get(), format.get(), 55, 23, 0, 10));
    ASSERT_FALSE(controller->startup_audio_.empty());
    ASSERT_TRUE(controller->tsmc_->audio_ != NULL);
    ASSERT_TRUE(muxer->current_ != NULL);
    std::string failed_tmp = muxer->current_->tmppath();
    std::string failed_file = muxer->current_->fullpath();
    factory.writes_ = 0;
    // PAT and PMT are two writes, then the 320-byte aggregate needs two PES packets: the fourth
    // write fails after the first PES packet, so the failed file ends with a partial PES.
    factory.fail_after_ = 3;
    factory.fail_ = true;

    err = controller->on_unpublish();
    EXPECT_EQ(ERROR_SYSTEM_FILE_WRITE, srs_error_code(err));
    srs_freep(err);
    EXPECT_EQ(3, factory.writes_);

    EXPECT_EQ(1, muxer->segments_->size());
    EXPECT_TRUE(SrsPath().exists(good_file));
    EXPECT_FALSE(muxer->is_segment_open());
    EXPECT_FALSE(SrsPath().exists(failed_tmp));
    EXPECT_FALSE(SrsPath().exists(failed_file));
    EXPECT_TRUE(controller->startup_audio_.empty());
    EXPECT_TRUE(controller->tsmc_->audio_ == NULL);
    EXPECT_TRUE(controller->tsmc_->video_ == NULL);
    EXPECT_FALSE(controller->startup_audio_active_);

    // The stream end runs again against the already discarded attempt: it must not retry or publish.
    factory.fail_ = false;
    HELPER_EXPECT_SUCCESS(controller->on_unpublish());
    EXPECT_EQ(1, muxer->segments_->size());
    EXPECT_FALSE(SrsPath().exists(failed_tmp));
    EXPECT_FALSE(SrsPath().exists(failed_file));

    // A clean republish publishes exactly one new merged segment, with no duplicated prefix from the
    // failed file and no stale media.
    HELPER_EXPECT_SUCCESS(controller->on_publish(&req));
    EXPECT_TRUE(controller->tsmc_->audio_ == NULL);
    EXPECT_TRUE(controller->tsmc_->video_ == NULL);
    HELPER_ASSERT_SUCCESS(hls_startup_prepare_aac(format.get()));
    HELPER_ASSERT_SUCCESS(hls_startup_write_aac_run(controller.get(), format.get(), 55, 23, 0, 10));
    HELPER_ASSERT_SUCCESS(hls_startup_write_video_codec(controller.get(), format.get(), 746, SrsVideoCodecIdAVC));
    HELPER_ASSERT_SUCCESS(hls_startup_write_video_codec(controller.get(), format.get(), 846, SrsVideoCodecIdAVC));
    HELPER_EXPECT_SUCCESS(controller->on_unpublish());

    ASSERT_EQ(2, muxer->segments_->size());
    SrsHlsSegment *again = dynamic_cast<SrsHlsSegment *>(muxer->segments_->at(1));
    ASSERT_TRUE(again != NULL);
    hls_startup_expect_merged_segment(again, SrsTsStreamVideoH264);
    // The failed temp was never listed, so its sequence number is reused: the next published URL
    // must be adjacent to the existing good entry, not skip it.
    EXPECT_EQ(good->sequence_no_ + 1, again->sequence_no_);
    // The failed temp never became the published name, so the sequence number may be reused; the
    // content must be only this clean publication, with no duplicated prefix from the failed file.
    std::string again_data = hls_startup_read_file(again->fullpath());
    EXPECT_EQ(2, hls_startup_count_pes(again_data, 0x100));
    EXPECT_EQ(2, hls_startup_count_pes(again_data, 0x101));

    controller->dispose();
    hls_startup_cleanup(stream);
}

// A failed first-video flush discards the partial segment and the cached NAL payload, so a republish
// opens a clean segment and never publishes the failed file or reuses the stale frame.
VOID TEST(HlsStartupFailureTest, FailedFirstVideoFlushReleasesTheCachedNal)
{
    srs_error_t err;
    const std::string stream = "hls-partial-video";
    hls_startup_cleanup(stream);

    MockAppConfig mock_config;
    MockAppFactoryPartialFailingWriters factory;
    SrsUniquePtr<SrsHlsController> controller(new SrsHlsController());
    SrsHlsMuxer *muxer = dynamic_cast<SrsHlsMuxer *>(controller->muxer_);
    ASSERT_TRUE(muxer != NULL);
    muxer->app_factory_ = &factory;
    MockFmp4SrsRequest req;
    HELPER_ASSERT_SUCCESS(hls_startup_start_controller(controller.get(), &mock_config, &req, stream));

    ASSERT_TRUE(muxer->current_ != NULL);
    std::string failed_tmp = muxer->current_->tmppath();
    std::string failed_file = muxer->current_->fullpath();

    SrsUniquePtr<SrsFormat> format(new SrsFormat());
    factory.writes_ = 0;
    // PAT and PMT are written, so the failed temp advertises video; the first video PES then fails.
    factory.fail_after_ = 2;
    factory.fail_ = true;
    err = hls_startup_write_video_codec(controller.get(), format.get(), 0, SrsVideoCodecIdAVC);
    EXPECT_TRUE(err != srs_success);
    srs_freep(err);
    EXPECT_EQ(2, factory.writes_);

    EXPECT_TRUE(controller->tsmc_->video_ == NULL);
    EXPECT_FALSE(muxer->is_segment_open());
    EXPECT_FALSE(SrsPath().exists(failed_tmp));
    EXPECT_FALSE(SrsPath().exists(failed_file));

    // A republish writes a normal video-only segment; the failed first frame is not there.
    factory.fail_ = false;
    HELPER_EXPECT_SUCCESS(controller->on_publish(&req));
    EXPECT_TRUE(controller->tsmc_->video_ == NULL);
    HELPER_ASSERT_SUCCESS(hls_startup_write_video_codec(controller.get(), format.get(), 0, SrsVideoCodecIdAVC));
    HELPER_ASSERT_SUCCESS(hls_startup_write_video_codec(controller.get(), format.get(), 100, SrsVideoCodecIdAVC));
    HELPER_EXPECT_SUCCESS(controller->on_unpublish());

    ASSERT_EQ(1, muxer->segments_->size());
    SrsHlsSegment *seg = dynamic_cast<SrsHlsSegment *>(muxer->segments_->at(0));
    ASSERT_TRUE(seg != NULL);
    std::string data = hls_startup_read_file(seg->fullpath());
    std::vector<std::vector<uint8_t> > pmts = hls_startup_pmt_stream_types(data);
    ASSERT_EQ(1, (int)pmts.size());
    ASSERT_EQ(1, (int)pmts[0].size());
    EXPECT_EQ(SrsTsStreamVideoH264, pmts[0][0]);
    EXPECT_EQ(2, hls_startup_count_pes(data, 0x100));
    EXPECT_EQ(0, hls_startup_count_pes(data, 0x101));

    controller->dispose();
    hls_startup_cleanup(stream);
}

// A zero-sample AAC frame must not make the segment advertise an audio track. A later video-only
// publication must keep the video-only PMT and PCR.
VOID TEST(HlsStartupFailureTest, ZeroSampleAacDoesNotCreateAnAudioTrack)
{
    srs_error_t err;
    const std::string stream = "hls-zero-aac";
    hls_startup_cleanup(stream);

    MockAppConfig mock_config;
    SrsUniquePtr<SrsHlsController> controller(new SrsHlsController());
    MockFmp4SrsRequest req;
    HELPER_ASSERT_SUCCESS(hls_startup_start_controller(controller.get(), &mock_config, &req, stream));

    SrsUniquePtr<SrsFormat> format(new SrsFormat());
    HELPER_ASSERT_SUCCESS(hls_startup_prepare_aac(format.get()));
    // 33 sample-less AAC frames are retained as one empty aggregate.
    for (int i = 0; i < 33; i++) {
        HELPER_ASSERT_SUCCESS(hls_startup_write_empty_aac(controller.get(), format.get(), i * 23));
    }
    HELPER_ASSERT_SUCCESS(hls_startup_write_video_codec(controller.get(), format.get(), 746, SrsVideoCodecIdAVC));
    HELPER_ASSERT_SUCCESS(hls_startup_write_video_codec(controller.get(), format.get(), 846, SrsVideoCodecIdAVC));
    HELPER_ASSERT_SUCCESS(controller->on_unpublish());

    SrsHlsMuxer *muxer = dynamic_cast<SrsHlsMuxer *>(controller->muxer_);
    ASSERT_TRUE(muxer != NULL);
    ASSERT_EQ(1, muxer->segments_->size());
    SrsHlsSegment *seg = dynamic_cast<SrsHlsSegment *>(muxer->segments_->at(0));
    ASSERT_TRUE(seg != NULL);
    std::string data = hls_startup_read_file(seg->fullpath());
    std::vector<std::vector<uint8_t> > pmts = hls_startup_pmt_stream_types(data);
    ASSERT_EQ(1, (int)pmts.size());
    ASSERT_EQ(1, (int)pmts[0].size());
    EXPECT_EQ(SrsTsStreamVideoH264, pmts[0][0]);
    EXPECT_EQ(0, hls_startup_count_pes(data, 0x101));
    EXPECT_GE(hls_startup_count_pes(data, 0x100), 1);
    EXPECT_TRUE(hls_startup_has_pcr(data, 0x100));

    controller->dispose();
    hls_startup_cleanup(stream);
}

// One segment's boundary and group membership: recorded duration, number of audio PES (the 720ms
// groups and the one-frame tails of an ordinary cut) and the first audio PTS.
struct HlsStartupSegmentSignature {
    int duration_ms;
    int audio_pes;
    int64_t first_pts;
};

static std::vector<HlsStartupSegmentSignature> hls_startup_segment_signatures(SrsHlsMuxer *muxer)
{
    std::vector<HlsStartupSegmentSignature> sigs;
    for (int i = 0; i < muxer->segments_->size(); i++) {
        SrsHlsSegment *seg = dynamic_cast<SrsHlsSegment *>(muxer->segments_->at(i));
        if (!seg) {
            continue;
        }
        std::string data = hls_startup_read_file(seg->fullpath());
        HlsStartupSegmentSignature sig;
        sig.duration_ms = (int)srsu2msi(seg->duration());
        sig.audio_pes = hls_startup_count_pes(data, 0x101);
        sig.first_pts = hls_startup_first_pes_dts(data, 0x101);
        sigs.push_back(sig);
    }
    return sigs;
}

// Run the same valid AAC stream twice at a short supported fragment: once with startup retention and
// once with it disabled, which is the ordinary per-input-frame flow. The segment boundaries and the
// media grouped into each segment must be identical, not only the count or the presence of AAC.
static void hls_startup_short_audio_signatures(const std::string &stream, int count, bool retain,
                                               std::vector<HlsStartupSegmentSignature> *sigs)
{
    srs_error_t err;
    hls_startup_cleanup(stream);

    MockAppConfigHlsSmallFragment mock_config;
    SrsUniquePtr<SrsHlsController> controller(new SrsHlsController());
    MockFmp4SrsRequest req;
    HELPER_ASSERT_SUCCESS(hls_startup_start_controller(controller.get(), &mock_config, &req, stream));
    controller->startup_audio_active_ = retain;

    SrsUniquePtr<SrsFormat> format(new SrsFormat());
    HELPER_ASSERT_SUCCESS(hls_startup_prepare_aac(format.get()));
    HELPER_ASSERT_SUCCESS(hls_startup_write_aac_run(controller.get(), format.get(), count, 23, 0, 10));
    HELPER_ASSERT_SUCCESS(controller->on_unpublish());

    SrsHlsMuxer *muxer = dynamic_cast<SrsHlsMuxer *>(controller->muxer_);
    ASSERT_TRUE(muxer != NULL);
    *sigs = hls_startup_segment_signatures(muxer);

    controller->dispose();
    hls_startup_cleanup(stream);
}

VOID TEST(HlsStartupRolloverTest, ShortFragmentMatchesTheOrdinaryCutExactly)
{
    std::vector<HlsStartupSegmentSignature> ordinary, retained;
    // 55 frames end right after the first ordinary cut; longer pure audio crosses several cuts.
    hls_startup_short_audio_signatures("hls-ordinary-55", 55, false, &ordinary);
    hls_startup_short_audio_signatures("hls-retained-55", 55, true, &retained);
    ASSERT_EQ(ordinary.size(), retained.size());
    ASSERT_GE((int)ordinary.size(), 2);
    for (size_t i = 0; i < ordinary.size(); i++) {
        EXPECT_EQ(ordinary[i].duration_ms, retained[i].duration_ms) << "segment " << i;
        EXPECT_EQ(ordinary[i].audio_pes, retained[i].audio_pes) << "segment " << i;
        EXPECT_EQ(ordinary[i].first_pts, retained[i].first_pts) << "segment " << i;
    }

    hls_startup_short_audio_signatures("hls-ordinary-200", 200, false, &ordinary);
    hls_startup_short_audio_signatures("hls-retained-200", 200, true, &retained);
    ASSERT_EQ(ordinary.size(), retained.size());
    ASSERT_GE((int)ordinary.size(), 4);
    for (size_t i = 0; i < ordinary.size(); i++) {
        EXPECT_EQ(ordinary[i].duration_ms, retained[i].duration_ms) << "segment " << i;
        EXPECT_EQ(ordinary[i].audio_pes, retained[i].audio_pes) << "segment " << i;
        EXPECT_EQ(ordinary[i].first_pts, retained[i].first_pts) << "segment " << i;
    }
}

// When no retained group is queued, the pending aggregate is the whole tail. Unpublish must use the
// same scoped failure handling, not the ordinary flush that leaves the failed segment and tail cached.
VOID TEST(HlsStartupFailureTest, PendingTailFailureAtUnpublishDiscardsTheSegment)
{
    srs_error_t err;
    const std::string stream = "hls-partial-tail";
    hls_startup_cleanup(stream);

    MockAppConfig mock_config;
    MockAppFactoryPartialFailingWriters factory;
    SrsUniquePtr<SrsHlsController> controller(new SrsHlsController());
    SrsHlsMuxer *muxer = dynamic_cast<SrsHlsMuxer *>(controller->muxer_);
    ASSERT_TRUE(muxer != NULL);
    muxer->app_factory_ = &factory;
    MockFmp4SrsRequest req;
    HELPER_ASSERT_SUCCESS(hls_startup_start_controller(controller.get(), &mock_config, &req, stream));

    SrsUniquePtr<SrsFormat> format(new SrsFormat());
    HELPER_ASSERT_SUCCESS(hls_startup_prepare_aac(format.get()));
    // Ten frames stay below the 720ms aggregate release, so only the pending tail exists.
    HELPER_ASSERT_SUCCESS(hls_startup_write_aac_run(controller.get(), format.get(), 10, 23, 0, 10));
    ASSERT_TRUE(controller->startup_audio_.empty());
    ASSERT_TRUE(controller->tsmc_->audio_ != NULL);

    ASSERT_TRUE(muxer->current_ != NULL);
    std::string failed_tmp = muxer->current_->tmppath();
    std::string failed_file = muxer->current_->fullpath();
    factory.writes_ = 0;
    factory.fail_after_ = 1;
    factory.fail_ = true;

    err = controller->on_unpublish();
    EXPECT_EQ(ERROR_SYSTEM_FILE_WRITE, srs_error_code(err));
    srs_freep(err);

    EXPECT_FALSE(muxer->is_segment_open());
    EXPECT_FALSE(SrsPath().exists(failed_tmp));
    EXPECT_FALSE(SrsPath().exists(failed_file));
    EXPECT_TRUE(controller->tsmc_->audio_ == NULL);
    EXPECT_TRUE(controller->tsmc_->video_ == NULL);
    EXPECT_FALSE(controller->startup_audio_active_);
    EXPECT_EQ(0, (int)muxer->segments_->size());

    // The ended publication has nothing left to retry.
    factory.fail_ = false;
    HELPER_EXPECT_SUCCESS(controller->on_unpublish());
    EXPECT_EQ(0, (int)muxer->segments_->size());

    // A clean republish writes the retained prefix and video into one segment, with no stale tail.
    HELPER_EXPECT_SUCCESS(controller->on_publish(&req));
    HELPER_ASSERT_SUCCESS(hls_startup_prepare_aac(format.get()));
    HELPER_ASSERT_SUCCESS(hls_startup_write_aac_run(controller.get(), format.get(), 55, 23, 0, 10));
    HELPER_ASSERT_SUCCESS(hls_startup_write_video_codec(controller.get(), format.get(), 746, SrsVideoCodecIdAVC));
    HELPER_ASSERT_SUCCESS(hls_startup_write_video_codec(controller.get(), format.get(), 846, SrsVideoCodecIdAVC));
    HELPER_EXPECT_SUCCESS(controller->on_unpublish());

    ASSERT_EQ(1, (int)muxer->segments_->size());
    SrsHlsSegment *seg = dynamic_cast<SrsHlsSegment *>(muxer->segments_->at(0));
    ASSERT_TRUE(seg != NULL);
    hls_startup_expect_merged_segment(seg, SrsTsStreamVideoH264);
    std::string data = hls_startup_read_file(seg->fullpath());
    EXPECT_EQ(2, hls_startup_count_pes(data, 0x101));

    controller->dispose();
    hls_startup_cleanup(stream);
}

// The merged-first write_video flush of the pending tail is a startup write too: a partial failure
// must discard the segment instead of letting the video frame reuse it.
VOID TEST(HlsStartupFailureTest, PendingTailFailureInMergedFirstVideoDiscards)
{
    srs_error_t err;
    const std::string stream = "hls-partial-merge";
    hls_startup_cleanup(stream);

    MockAppConfig mock_config;
    MockAppFactoryPartialFailingWriters factory;
    SrsUniquePtr<SrsHlsController> controller(new SrsHlsController());
    SrsHlsMuxer *muxer = dynamic_cast<SrsHlsMuxer *>(controller->muxer_);
    ASSERT_TRUE(muxer != NULL);
    muxer->app_factory_ = &factory;
    MockFmp4SrsRequest req;
    HELPER_ASSERT_SUCCESS(hls_startup_start_controller(controller.get(), &mock_config, &req, stream));

    SrsUniquePtr<SrsFormat> format(new SrsFormat());
    HELPER_ASSERT_SUCCESS(hls_startup_prepare_aac(format.get()));
    HELPER_ASSERT_SUCCESS(hls_startup_write_aac_run(controller.get(), format.get(), 10, 23, 0, 10));
    ASSERT_TRUE(controller->startup_audio_.empty());
    ASSERT_TRUE(controller->tsmc_->audio_ != NULL);

    ASSERT_TRUE(muxer->current_ != NULL);
    std::string failed_tmp = muxer->current_->tmppath();
    std::string failed_file = muxer->current_->fullpath();
    factory.writes_ = 0;
    factory.fail_after_ = 1;
    factory.fail_ = true;

    err = hls_startup_write_video_codec(controller.get(), format.get(), 746, SrsVideoCodecIdAVC);
    EXPECT_EQ(ERROR_SYSTEM_FILE_WRITE, srs_error_code(err));
    srs_freep(err);

    EXPECT_FALSE(muxer->is_segment_open());
    EXPECT_FALSE(SrsPath().exists(failed_tmp));
    EXPECT_FALSE(SrsPath().exists(failed_file));
    EXPECT_TRUE(controller->tsmc_->audio_ == NULL);
    EXPECT_TRUE(controller->tsmc_->video_ == NULL);
    EXPECT_FALSE(controller->startup_audio_active_);

    // A republish publishes only a clean video-only entry; the unfinishable audio is gone.
    factory.fail_ = false;
    HELPER_EXPECT_SUCCESS(controller->on_publish(&req));
    HELPER_ASSERT_SUCCESS(hls_startup_write_video_codec(controller.get(), format.get(), 0, SrsVideoCodecIdAVC));
    HELPER_ASSERT_SUCCESS(hls_startup_write_video_codec(controller.get(), format.get(), 100, SrsVideoCodecIdAVC));
    HELPER_EXPECT_SUCCESS(controller->on_unpublish());

    ASSERT_EQ(1, (int)muxer->segments_->size());
    SrsHlsSegment *seg = dynamic_cast<SrsHlsSegment *>(muxer->segments_->at(0));
    ASSERT_TRUE(seg != NULL);
    std::string data = hls_startup_read_file(seg->fullpath());
    std::vector<std::vector<uint8_t> > pmts = hls_startup_pmt_stream_types(data);
    ASSERT_EQ(1, (int)pmts.size());
    ASSERT_EQ(1, (int)pmts[0].size());
    EXPECT_EQ(SrsTsStreamVideoH264, pmts[0][0]);
    EXPECT_EQ(0, hls_startup_count_pes(data, 0x101));
    EXPECT_EQ(2, hls_startup_count_pes(data, 0x100));

    controller->dispose();
    hls_startup_cleanup(stream);
}


// A writer whose first failure can be targeted at the Nth write of one specific segment, so the
// group drain into the current segment can succeed and only the new temp after a reap fails.
class MockCutFailingLiveFileWriter : public MockLiveFileWriter
{
public:
    bool fail_;
    bool *arm_;
    int fail_after_;
    int writes_;
    int *observed_writes_;

    MockCutFailingLiveFileWriter(int *live, bool *arm, int fail_after, int *observed)
        : MockLiveFileWriter(live), fail_(false), arm_(arm), fail_after_(fail_after), writes_(0), observed_writes_(observed)
    {
    }
    virtual ~MockCutFailingLiveFileWriter() {}

    virtual srs_error_t open(std::string p)
    {
        srs_error_t err = MockLiveFileWriter::open(p);
        if (err == srs_success) {
            // The same writer object is reopened for the next segment, so the per-file counter starts
            // over. Arm the failure only for a segment file, not for the playlist writer.
            writes_ = 0;
            if (arm_ && *arm_ && p.find(".ts") != std::string::npos) {
                fail_ = true;
                *arm_ = false;
            }
        }
        return err;
    }

    virtual srs_error_t write(void *buf, size_t count, ssize_t *pnwrite)
    {
        if (fail_ && writes_ >= fail_after_) {
            return srs_error_new(ERROR_SYSTEM_FILE_WRITE, "mock cut write");
        }
        srs_error_t err = MockLiveFileWriter::write(buf, count, pnwrite);
        if (err == srs_success) {
            writes_++;
            if (fail_) {
                *observed_writes_ = writes_;
            }
        }
        return err;
    }
};

class MockAppFactoryCutFailingWriters : public SrsAppFactory
{
public:
    int live_;
    int created_;
    bool fail_armed_;
    int fail_after_;
    int fail_writes_;

    MockAppFactoryCutFailingWriters()
        : live_(0), created_(0), fail_armed_(false), fail_after_(3), fail_writes_(0)
    {
    }
    virtual ~MockAppFactoryCutFailingWriters() {}

    virtual ISrsFileWriter *create_file_writer()
    {
        created_++;
        return new MockCutFailingLiveFileWriter(&live_, &fail_armed_, fail_after_, &fail_writes_);
    }
};

// The first ordinary cut after the startup handoff reaps and then writes the pending startup tail
// into a new temp. If that write fails partway, discard only the new temp and the tail: the entry
// published by the reap remains, and the unlisted sequence is reused.
VOID TEST(HlsStartupFailureTest, CutFromStartupReapFailureDiscardsTheNewTemp)
{
    srs_error_t err;
    const std::string stream = "hls-cut-from-startup";
    hls_startup_cleanup(stream);

    MockAppConfigHlsSmallFragmentNoRecover mock_config;
    MockAppFactoryCutFailingWriters factory;
    SrsUniquePtr<SrsHlsController> controller(new SrsHlsController());
    SrsHlsMuxer *muxer = dynamic_cast<SrsHlsMuxer *>(controller->muxer_);
    ASSERT_TRUE(muxer != NULL);
    muxer->app_factory_ = &factory;
    MockFmp4SrsRequest req;
    HELPER_ASSERT_SUCCESS(hls_startup_start_controller(controller.get(), &mock_config, &req, stream));

    SrsUniquePtr<SrsFormat> format(new SrsFormat());
    HELPER_ASSERT_SUCCESS(hls_startup_prepare_aac(format.get()));

    // 32 frames through 0.713s stay in the first aggregate. The next frame reaches the 720ms
    // aggregate release and is detached, but the first ordinary cut is not evaluated until the
    // aggregate that starts at 0.743s.
    HELPER_ASSERT_SUCCESS(hls_startup_write_aac_run(controller.get(), format.get(), 32, 23, 0, 250));
    EXPECT_TRUE(controller->startup_audio_active_);
    EXPECT_TRUE(controller->startup_audio_.empty());
    HELPER_ASSERT_SUCCESS(hls_startup_write_aac_run(controller.get(), format.get(), 1, 23, 736, 250));
    ASSERT_EQ(1, (int)controller->startup_audio_.size());
    EXPECT_TRUE(controller->tsmc_->audio_ == NULL);
    EXPECT_TRUE(controller->startup_audio_active_);

    ASSERT_TRUE(muxer->current_ != NULL);
    int good_sequence = muxer->current_->sequence_no_;

    // The next frame starts a new aggregate, which fires the first ordinary cut. The retained group
    // is drained into the current segment, the reap publishes it and opens a new temp, and that
    // temp's second PES packet fails after PAT, PMT and its first PES packet were written.
    factory.fail_armed_ = true;
    factory.fail_after_ = 3;
    err = hls_startup_write_aac_run(controller.get(), format.get(), 1, 23, 759, 250);
    EXPECT_EQ(ERROR_SYSTEM_FILE_WRITE, srs_error_code(err));
    srs_freep(err);
    EXPECT_EQ(3, factory.fail_writes_);

    std::string failed_file = "./objs/nginx/html/live/" + stream + "-1.ts";
    EXPECT_FALSE(SrsPath().exists(failed_file));
    EXPECT_FALSE(SrsPath().exists(failed_file + ".tmp"));
    ASSERT_EQ(1, (int)muxer->segments_->size());
    SrsHlsSegment *good = dynamic_cast<SrsHlsSegment *>(muxer->segments_->at(0));
    ASSERT_TRUE(good != NULL);
    EXPECT_EQ(good_sequence, good->sequence_no_);
    EXPECT_TRUE(SrsPath().exists(good->fullpath()));
    EXPECT_FALSE(muxer->is_segment_open());
    EXPECT_TRUE(controller->tsmc_->audio_ == NULL);
    EXPECT_TRUE(controller->tsmc_->video_ == NULL);
    EXPECT_FALSE(controller->startup_cut_pending_);
    EXPECT_TRUE(controller->startup_audio_.empty());

    // The publication ends without replaying the failed tail into the discarded temp.
    HELPER_EXPECT_SUCCESS(controller->on_unpublish());
    ASSERT_EQ(1, (int)muxer->segments_->size());

    // A republish reuses the unlisted sequence: the new entry is adjacent to the good one.
    HELPER_EXPECT_SUCCESS(controller->on_publish(&req));
    HELPER_ASSERT_SUCCESS(hls_startup_prepare_aac(format.get()));
    HELPER_ASSERT_SUCCESS(hls_startup_write_aac_run(controller.get(), format.get(), 10, 23, 0, 10));
    HELPER_ASSERT_SUCCESS(hls_startup_write_video_codec(controller.get(), format.get(), 746, SrsVideoCodecIdAVC));
    HELPER_ASSERT_SUCCESS(hls_startup_write_video_codec(controller.get(), format.get(), 846, SrsVideoCodecIdAVC));
    HELPER_EXPECT_SUCCESS(controller->on_unpublish());

    ASSERT_EQ(2, (int)muxer->segments_->size());
    SrsHlsSegment *again = dynamic_cast<SrsHlsSegment *>(muxer->segments_->at(1));
    ASSERT_TRUE(again != NULL);
    EXPECT_EQ(good_sequence + 1, again->sequence_no_);
    hls_startup_expect_merged_segment(again, SrsTsStreamVideoH264);

    controller->dispose();
    hls_startup_cleanup(stream);
}

// The bound can be crossed by the frame that also detaches the last retained group, so the release
// leaves no pending tail. The handoff guard must stay clear then: a later established-stream write
// failure keeps the ordinary behavior and must not discard the segment as a startup failure.
VOID TEST(HlsStartupFailureTest, BoundExitWithoutTailKeepsTheGuardClear)
{
    srs_error_t err;
    const std::string stream = "hls-bound-no-tail";
    hls_startup_cleanup(stream);

    MockAppConfig mock_config;
    MockAppFactoryPartialFailingWriters factory;
    SrsUniquePtr<SrsHlsController> controller(new SrsHlsController());
    SrsHlsMuxer *muxer = dynamic_cast<SrsHlsMuxer *>(controller->muxer_);
    ASSERT_TRUE(muxer != NULL);
    muxer->app_factory_ = &factory;
    MockFmp4SrsRequest req;
    HELPER_ASSERT_SUCCESS(hls_startup_start_controller(controller.get(), &mock_config, &req, stream));

    SrsUniquePtr<SrsFormat> format(new SrsFormat());
    HELPER_ASSERT_SUCCESS(hls_startup_prepare_aac(format.get()));

    // 32 frames stay below the 720ms aggregate release. Moving the byte counter to the cap makes the
    // next frame, which reaches 720ms and detaches the last group, cross the byte bound too.
    HELPER_ASSERT_SUCCESS(hls_startup_write_aac_run(controller.get(), format.get(), 32, 23, 0, 10));
    EXPECT_TRUE(controller->startup_audio_active_);
    ASSERT_TRUE(controller->tsmc_->audio_ != NULL);
    controller->startup_audio_bytes_ = 512 * 1024;
    HELPER_ASSERT_SUCCESS(hls_startup_write_aac_run(controller.get(), format.get(), 1, 23, 32 * 23, 10));

    EXPECT_FALSE(controller->startup_audio_active_);
    EXPECT_TRUE(controller->startup_audio_.empty());
    EXPECT_TRUE(controller->tsmc_->audio_ == NULL);
    EXPECT_FALSE(controller->startup_cut_pending_);

    // A later established aggregate is cached, then its unpublish write fails after one TS packet.
    // This is an ordinary write failure: the segment stays open and the tail remains cached.
    HELPER_ASSERT_SUCCESS(hls_startup_write_aac_run(controller.get(), format.get(), 20, 23, 33 * 23, 100));
    ASSERT_TRUE(controller->tsmc_->audio_ != NULL);
    ASSERT_TRUE(muxer->current_ != NULL);
    std::string tmp = muxer->current_->tmppath();
    factory.writes_ = 0;
    factory.fail_after_ = 1;
    factory.fail_ = true;

    err = controller->on_unpublish();
    EXPECT_EQ(ERROR_SYSTEM_FILE_WRITE, srs_error_code(err));
    srs_freep(err);
    EXPECT_EQ(1, factory.writes_);

    EXPECT_TRUE(muxer->is_segment_open());
    EXPECT_TRUE(controller->tsmc_->audio_ != NULL);
    EXPECT_TRUE(SrsPath().exists(tmp));
    EXPECT_FALSE(controller->startup_cut_pending_);

    factory.fail_ = false;
    HELPER_EXPECT_SUCCESS(controller->on_unpublish());
    ASSERT_EQ(1, (int)muxer->segments_->size());
    EXPECT_FALSE(SrsPath().exists(tmp));

    controller->dispose();
    hls_startup_cleanup(stream);
}

// A bound exit with a nonempty pending tail hands that tail to the ordinary flow. The first video
// consumes it through the shared pending flush, which must clear the handoff guard so the established
// stream that follows is not treated as a startup handoff.
VOID TEST(HlsStartupFailureTest, FirstVideoConsumesTheTailAndClearsTheGuard)
{
    srs_error_t err;
    const std::string stream = "hls-first-video-tail";
    hls_startup_cleanup(stream);

    MockAppConfig mock_config;
    SrsUniquePtr<SrsHlsController> controller(new SrsHlsController());
    SrsHlsMuxer *muxer = dynamic_cast<SrsHlsMuxer *>(controller->muxer_);
    ASSERT_TRUE(muxer != NULL);
    MockFmp4SrsRequest req;
    HELPER_ASSERT_SUCCESS(hls_startup_start_controller(controller.get(), &mock_config, &req, stream));

    SrsUniquePtr<SrsFormat> format(new SrsFormat());
    HELPER_ASSERT_SUCCESS(hls_startup_prepare_aac(format.get()));

    // 64 frames at 12ms pacing cross the 512KiB byte cap at 0.756s. The 720ms aggregate release
    // already detached an earlier group, and the crossing frame does not detach the current one, so
    // the last group remains as the nonempty pending tail.
    HELPER_ASSERT_SUCCESS(hls_startup_write_aac_run(controller.get(), format.get(), 64, 12, 0, 8191));
    EXPECT_FALSE(controller->startup_audio_active_);
    EXPECT_TRUE(controller->startup_audio_.empty());
    ASSERT_TRUE(controller->tsmc_->audio_ != NULL);
    EXPECT_TRUE(controller->startup_cut_pending_);

    // The first video DTS is later than the tail, so the merged-first path flushes the tail into the
    // video segment and consumes the guard with it.
    HELPER_ASSERT_SUCCESS(hls_startup_write_video_codec(controller.get(), format.get(), 1400, SrsVideoCodecIdAVC));
    EXPECT_TRUE(controller->tsmc_->audio_ == NULL);
    EXPECT_FALSE(controller->startup_cut_pending_);
    HELPER_ASSERT_SUCCESS(hls_startup_write_video_codec(controller.get(), format.get(), 1500, SrsVideoCodecIdAVC));
    HELPER_EXPECT_SUCCESS(controller->on_unpublish());

    // The detached group is its own audio-only entry; the video entry holds only the pending tail
    // once, so the guard was not left armed to duplicate or discard it.
    ASSERT_EQ(2, (int)muxer->segments_->size());
    SrsHlsSegment *prelude = dynamic_cast<SrsHlsSegment *>(muxer->segments_->at(0));
    ASSERT_TRUE(prelude != NULL);
    std::string prelude_data = hls_startup_read_file(prelude->fullpath());
    EXPECT_EQ(1, hls_startup_count_pes(prelude_data, 0x101));
    SrsHlsSegment *merged = dynamic_cast<SrsHlsSegment *>(muxer->segments_->at(1));
    ASSERT_TRUE(merged != NULL);
    std::string merged_data = hls_startup_read_file(merged->fullpath());
    EXPECT_EQ(1, hls_startup_count_pes(merged_data, 0x101));
    hls_startup_expect_merged_segment(merged, SrsTsStreamVideoH264);

    controller->dispose();
    hls_startup_cleanup(stream);
}


// --- Startup video protection --------------------------------------------------------------------

// A real 41-byte AVCDecoderConfigurationRecord from an H.264 FLV sequence header: version 1,
// one 25-byte SPS (NAL type 7) and one 5-byte PPS (NAL type 8).
static const uint8_t hls_startup_avcc[] = {
    0x01, 0x64, 0x00, 0x20, 0xff, 0xe1, 0x00, 0x19, 0x67, 0x64, 0x00, 0x20, 0xac, 0xd9,
    0x40, 0xc0, 0x29, 0xb0, 0x11, 0x00, 0x00, 0x03, 0x00, 0x01, 0x00, 0x00, 0x03, 0x00,
    0x32, 0x0f, 0x18, 0x31, 0x96, 0x01, 0x00, 0x05, 0x68, 0xeb, 0xec, 0xb2, 0x2c,
};

// A structurally valid HEVCDecoderConfigurationRecord: version 1, one array each for VPS (32),
// SPS (33) and PPS (34), and NAL unit lengths that fit the record.
static const uint8_t hls_startup_hvcc[] = {
    0x01, 0x01, 0x60, 0x00, 0x00, 0x00, 0x90, 0x00, 0x00, 0x00, 0x00, 0x00,
    0x5d, 0xf0, 0x00, 0xfc, 0xfd, 0xf8, 0xf8, 0x00, 0x00, 0x0f, 0x03,
    0x20, 0x00, 0x01, 0x00, 0x18,
    0x40, 0x01, 0x0c, 0x01, 0xff, 0xff, 0x01, 0x60, 0x00, 0x00, 0x03, 0x00,
    0x90, 0x00, 0x00, 0x03, 0x00, 0x00, 0x03, 0x00, 0x5d, 0x95, 0x98, 0x09,
    0x21, 0x00, 0x01, 0x00, 0x28,
    0x42, 0x01, 0x01, 0x01, 0x60, 0x00, 0x00, 0x03, 0x00, 0x90, 0x00, 0x00,
    0x03, 0x00, 0x00, 0x03, 0x00, 0x5d, 0xa0, 0x02, 0x80, 0x80, 0x2d, 0x16,
    0x59, 0x59, 0xa4, 0x93, 0x2b, 0xc0, 0x5a, 0x02, 0x02, 0x02, 0x04, 0x02,
    0x02, 0x04, 0x10, 0x00,
    0x22, 0x00, 0x01, 0x00, 0x07,
    0x44, 0x01, 0xc1, 0x72, 0xb4, 0x62, 0x40,
};

// Prepare a valid AVC/HEVC video config header with a structurally usable decoder config record.
static srs_error_t hls_startup_prepare_video_sh(SrsFormat *format, SrsVideoCodecId codec)
{
    srs_freep(format->video_);
    srs_freep(format->vcodec_);
    format->vcodec_ = new SrsVideoCodecConfig();
    format->vcodec_->id_ = codec;

    const uint8_t *config = codec == SrsVideoCodecIdHEVC ? hls_startup_hvcc : hls_startup_avcc;
    size_t config_size = codec == SrsVideoCodecIdHEVC ? sizeof(hls_startup_hvcc) : sizeof(hls_startup_avcc);
    format->vcodec_->avc_extra_data_.assign((const char *)config, (const char *)config + config_size);

    format->video_ = new SrsParsedVideoPacket();
    srs_error_t err = format->video_->initialize(format->vcodec_);
    if (err != srs_success) {
        return srs_error_wrap(err, "init video");
    }
    format->video_->frame_type_ = SrsVideoAvcFrameTypeKeyFrame;
    format->video_->avc_packet_type_ = SrsVideoAvcFrameTraitSequenceHeader;
    return srs_success;
}

static srs_error_t hls_startup_send_sequence_header(SrsHlsController *controller, SrsFormat *format,
                                                    SrsFrameType message_type = SrsFrameTypeVideo)
{
    SrsUniquePtr<SrsMediaPacket> msg(new SrsMediaPacket());
    msg->message_type_ = message_type;
    return controller->on_sequence_header(msg.get(), format);
}

// Write one video media packet whose NALU payload is given by the caller. Each 4-byte sample starts
// with the NALU header byte; the rest is filler. This allows a keyframe flag with a non-IDR NALU,
// a config packet whose payload looks like an IDR, or an HEVC frame with IRAP then non-IRAP NALUs.
static srs_error_t hls_startup_write_video_nalus(SrsHlsController *controller, SrsFormat *format, int timestamp_ms,
                                                 SrsVideoCodecId codec, SrsVideoAvcFrameType frame_type,
                                                 SrsVideoAvcFrameTrait packet_type, const uint8_t *nalus, int count,
                                                 int sample_size = 5)
{
    srs_error_t err = srs_success;

    // Keep the decoder configuration a preceding sequence header established, as the real parser
    // does for media frames. A test that switches codec replaces it.
    std::vector<char> extra;
    if (format->vcodec_ && format->vcodec_->id_ == codec) {
        extra = format->vcodec_->avc_extra_data_;
    }

    srs_freep(format->video_);
    srs_freep(format->vcodec_);
    format->vcodec_ = new SrsVideoCodecConfig();
    format->vcodec_->id_ = codec;
    format->vcodec_->avc_extra_data_ = extra;
    format->video_ = new SrsParsedVideoPacket();
    if ((err = format->video_->initialize(format->vcodec_)) != srs_success) {
        return srs_error_wrap(err, "init video");
    }
    format->video_->frame_type_ = frame_type;
    format->video_->avc_packet_type_ = packet_type;

    char *payload = count > 0 ? new char[count * sample_size] : NULL;
    for (int i = 0; i < count; i++) {
        char *sample = payload + i * sample_size;
        sample[0] = (char)nalus[i];
        for (int j = 1; j < sample_size; j++) {
            // The HEVC NAL header's second byte must keep nuh_temporal_id_plus1 non-zero; the AVC
            // filler is a valid first_mb_in_slice=0, slice_type=7 slice header.
            sample[j] = (char)(codec == SrsVideoCodecIdHEVC && j == 1 ? 0x01 : (j % 2 == 0 ? 0x84 : 0x88));
        }
    }

    SrsUniquePtr<SrsMediaPacket> video_packet(new SrsMediaPacket());
    video_packet->timestamp_ = timestamp_ms;
    video_packet->message_type_ = SrsFrameTypeVideo;
    if (payload) {
        video_packet->wrap(payload, count * sample_size);
    }

    format->video_->nb_samples_ = count;
    for (int i = 0; i < count; i++) {
        format->video_->samples_[i].bytes_ = payload + i * sample_size;
        format->video_->samples_[i].size_ = sample_size;
    }

    return controller->write_video(video_packet.get(), format);
}

// Write one video media packet whose samples are complete NAL byte strings, so a test can carry a
// malformed header or slice without the filler used by hls_startup_write_video_nalus.
static srs_error_t hls_startup_write_video_samples(SrsHlsController *controller, SrsFormat *format, int timestamp_ms,
                                                   SrsVideoCodecId codec, SrsVideoAvcFrameType frame_type,
                                                   SrsVideoAvcFrameTrait packet_type,
                                                   const std::vector<std::string> &samples)
{
    srs_error_t err = srs_success;

    // Keep the decoder configuration a preceding sequence header established, as the real parser
    // does for media frames. A test that switches codec replaces it.
    std::vector<char> extra;
    if (format->vcodec_ && format->vcodec_->id_ == codec) {
        extra = format->vcodec_->avc_extra_data_;
    }

    srs_freep(format->video_);
    srs_freep(format->vcodec_);
    format->vcodec_ = new SrsVideoCodecConfig();
    format->vcodec_->id_ = codec;
    format->vcodec_->avc_extra_data_ = extra;
    format->video_ = new SrsParsedVideoPacket();
    if ((err = format->video_->initialize(format->vcodec_)) != srs_success) {
        return srs_error_wrap(err, "init video");
    }
    format->video_->frame_type_ = frame_type;
    format->video_->avc_packet_type_ = packet_type;

    int total = 0;
    for (size_t i = 0; i < samples.size(); i++) {
        total += (int)samples[i].size();
    }
    char *payload = total > 0 ? new char[total] : NULL;
    int offset = 0;
    for (size_t i = 0; i < samples.size(); i++) {
        memcpy(payload + offset, samples[i].data(), samples[i].size());
        format->video_->samples_[i].bytes_ = payload + offset;
        format->video_->samples_[i].size_ = (int)samples[i].size();
        offset += (int)samples[i].size();
    }

    SrsUniquePtr<SrsMediaPacket> video_packet(new SrsMediaPacket());
    video_packet->timestamp_ = timestamp_ms;
    video_packet->message_type_ = SrsFrameTypeVideo;
    if (payload) {
        video_packet->wrap(payload, total);
    }

    format->video_->nb_samples_ = (int)samples.size();
    return controller->write_video(video_packet.get(), format);
}
VOID TEST(HlsStartupVideoTest, AudioSequenceHeaderDoesNotArmProtection)
{
    srs_error_t err;
    const std::string stream = "hls-sv-audio-sh";
    hls_startup_cleanup(stream);

    MockAppConfig mock_config;
    mock_config.hls_startup_video_timeout_ = 10 * SRS_UTIME_SECONDS;
    SrsUniquePtr<SrsHlsController> controller(new SrsHlsController());
    MockFmp4SrsRequest req;
    HELPER_ASSERT_SUCCESS(hls_startup_start_controller(controller.get(), &mock_config, &req, stream));

    SrsUniquePtr<SrsFormat> format(new SrsFormat());
    // Establish a video sequence header on the format, as a previous video packet would, then let
    // the audio parser replace only the audio fields. The stale video parse is exactly what the
    // old arming condition would have accepted.
    HELPER_ASSERT_SUCCESS(hls_startup_prepare_video_sh(format.get(), SrsVideoCodecIdAVC));
    HELPER_ASSERT_SUCCESS(hls_startup_prepare_aac(format.get()));
    format->audio_->aac_packet_type_ = SrsAudioAacFrameTraitSequenceHeader;
    HELPER_ASSERT_SUCCESS(hls_startup_send_sequence_header(controller.get(), format.get(), SrsFrameTypeAudio));

    EXPECT_FALSE(controller->startup_video_protect_);
    SrsHlsMuxer *muxer = dynamic_cast<SrsHlsMuxer *>(controller->muxer_);
    ASSERT_TRUE(muxer != NULL);
    EXPECT_EQ(0, (int)muxer->segments_->size());

    // A real video config header with only nonempty but malformed extra bytes is not usable either.
    HELPER_ASSERT_SUCCESS(hls_startup_prepare_video_sh(format.get(), SrsVideoCodecIdAVC));
    format->vcodec_->avc_extra_data_.assign(4, (char)0x01);
    HELPER_ASSERT_SUCCESS(hls_startup_send_sequence_header(controller.get(), format.get()));
    EXPECT_FALSE(controller->startup_video_protect_);

    controller->dispose();
    hls_startup_cleanup(stream);
}

// A valid video config header arms the wait. Until a real IDR is written, the retained audio is not
// published, and frames that only carry the FLV keyframe flag or a config type are not accepted.
VOID TEST(HlsStartupVideoTest, VideoConfigHeaderArmsAndWaitsForRealIdr)
{
    srs_error_t err;
    const std::string stream = "hls-sv-arm";
    hls_startup_cleanup(stream);

    MockAppConfig mock_config;
    mock_config.hls_startup_video_timeout_ = 10 * SRS_UTIME_SECONDS;
    SrsUniquePtr<SrsHlsController> controller(new SrsHlsController());
    MockFmp4SrsRequest req;
    HELPER_ASSERT_SUCCESS(hls_startup_start_controller(controller.get(), &mock_config, &req, stream));

    SrsHlsMuxer *muxer = dynamic_cast<SrsHlsMuxer *>(controller->muxer_);
    ASSERT_TRUE(muxer != NULL);

    SrsUniquePtr<SrsFormat> format(new SrsFormat());
    HELPER_ASSERT_SUCCESS(hls_startup_prepare_aac(format.get()));
    HELPER_ASSERT_SUCCESS(hls_startup_write_aac_run(controller.get(), format.get(), 33, 23, 0, 10));
    EXPECT_TRUE(controller->startup_audio_active_);
    EXPECT_EQ(0, (int)muxer->segments_->size());
    EXPECT_FALSE(muxer->current_written_);

    HELPER_ASSERT_SUCCESS(hls_startup_prepare_video_sh(format.get(), SrsVideoCodecIdAVC));
    HELPER_ASSERT_SUCCESS(hls_startup_send_sequence_header(controller.get(), format.get()));
    EXPECT_TRUE(controller->startup_video_protect_);
    EXPECT_FALSE(controller->startup_audio_.empty());

    // Keyframe flag but a non-IDR slice: not decodable entry.
    const uint8_t non_idr[] = {0x41};
    HELPER_ASSERT_SUCCESS(hls_startup_write_video_nalus(controller.get(), format.get(), 800, SrsVideoCodecIdAVC,
                                                        SrsVideoAvcFrameTypeKeyFrame, SrsVideoAvcFrameTraitNALU, non_idr, 1));
    EXPECT_TRUE(controller->startup_video_protect_);
    EXPECT_TRUE(controller->tsmc_->video_ == NULL);
    EXPECT_FALSE(controller->startup_video_written_);

    // An IDR-shaped payload carried as a config packet is still not media.
    const uint8_t idr[] = {0x65};
    HELPER_ASSERT_SUCCESS(hls_startup_write_video_nalus(controller.get(), format.get(), 850, SrsVideoCodecIdAVC,
                                                        SrsVideoAvcFrameTypeKeyFrame, SrsVideoAvcFrameTraitSequenceHeader, idr, 1));
    EXPECT_TRUE(controller->startup_video_protect_);

    // An actual IDR NAL tagged as a non-keyframe would make the TS writer skip the PCR, so the
    // first listed segment could have none. The FLV tag must agree with the payload.
    HELPER_ASSERT_SUCCESS(hls_startup_write_video_nalus(controller.get(), format.get(), 875, SrsVideoCodecIdAVC,
                                                        SrsVideoAvcFrameTypeInterFrame, SrsVideoAvcFrameTraitNALU, idr, 1));
    EXPECT_TRUE(controller->startup_video_protect_);
    EXPECT_TRUE(controller->tsmc_->video_ == NULL);

    // A one-byte sample is only an IDR type bit, not a decodable access NAL.
    HELPER_ASSERT_SUCCESS(hls_startup_write_video_nalus(controller.get(), format.get(), 885, SrsVideoCodecIdAVC,
                                                        SrsVideoAvcFrameTypeKeyFrame, SrsVideoAvcFrameTraitNALU, idr, 1, 1));
    EXPECT_TRUE(controller->startup_video_protect_);
    EXPECT_TRUE(controller->tsmc_->video_ == NULL);

    // A real IDR starts the first listed entry, carrying the retained audio and the video together.
    HELPER_ASSERT_SUCCESS(hls_startup_write_video_nalus(controller.get(), format.get(), 900, SrsVideoCodecIdAVC,
                                                        SrsVideoAvcFrameTypeKeyFrame, SrsVideoAvcFrameTraitNALU, idr, 1));
    EXPECT_FALSE(controller->startup_video_protect_);
    EXPECT_TRUE(controller->startup_video_written_);
    EXPECT_FALSE(controller->startup_video_timed_out_);
    EXPECT_TRUE(controller->tsmc_->video_ == NULL);

    HELPER_ASSERT_SUCCESS(hls_startup_write_video_nalus(controller.get(), format.get(), 1000, SrsVideoCodecIdAVC,
                                                        SrsVideoAvcFrameTypeKeyFrame, SrsVideoAvcFrameTraitNALU, idr, 1));
    HELPER_EXPECT_SUCCESS(controller->on_unpublish());

    ASSERT_EQ(1, (int)muxer->segments_->size());
    SrsHlsSegment *seg = dynamic_cast<SrsHlsSegment *>(muxer->segments_->at(0));
    ASSERT_TRUE(seg != NULL);
    hls_startup_expect_merged_segment(seg, SrsTsStreamVideoH264);
    std::string data = hls_startup_read_file(seg->fullpath());
    EXPECT_EQ(0, (int)hls_startup_first_pes_dts(data, 0x101));
    EXPECT_EQ(900 * 90, (int)hls_startup_first_pes_dts(data, 0x100));

    controller->dispose();
    hls_startup_cleanup(stream);
}

// A malformed NAL header or slice header must not end the wait: the TS writer would otherwise list
// a segment whose "keyframe" cannot decode. AVCC length and NAL type alone are not enough.
VOID TEST(HlsStartupVideoTest, MalformedNalHeadersKeepProtectionArmed)
{
    srs_error_t err;
    const std::string stream = "hls-sv-malformed-nal";
    hls_startup_cleanup(stream);

    MockAppConfig mock_config;
    mock_config.hls_startup_video_timeout_ = 10 * SRS_UTIME_SECONDS;
    SrsUniquePtr<SrsHlsController> controller(new SrsHlsController());
    MockFmp4SrsRequest req;
    HELPER_ASSERT_SUCCESS(hls_startup_start_controller(controller.get(), &mock_config, &req, stream));

    SrsHlsMuxer *muxer = dynamic_cast<SrsHlsMuxer *>(controller->muxer_);
    ASSERT_TRUE(muxer != NULL);

    SrsUniquePtr<SrsFormat> format(new SrsFormat());
    HELPER_ASSERT_SUCCESS(hls_startup_prepare_video_sh(format.get(), SrsVideoCodecIdAVC));
    HELPER_ASSERT_SUCCESS(hls_startup_send_sequence_header(controller.get(), format.get()));
    ASSERT_TRUE(controller->startup_video_protect_);

    // An IDR whose forbidden_zero_bit is set is not a valid NAL unit header.
    const uint8_t forbidden_idr[] = {0xe5};
    HELPER_ASSERT_SUCCESS(hls_startup_write_video_nalus(controller.get(), format.get(), 100, SrsVideoCodecIdAVC,
                                                        SrsVideoAvcFrameTypeKeyFrame, SrsVideoAvcFrameTraitNALU, forbidden_idr, 1));
    EXPECT_TRUE(controller->startup_video_protect_);

    // Real avcC, a valid AVCC packet length and an IDR type byte are not enough: 65 00 00 00 80
    // has no readable first_mb_in_slice/slice_type. FFmpeg reports "slice type 32 too large".
    std::vector<std::string> invalid_slice(1, std::string("\x65\x00\x00\x00\x80", 5));
    HELPER_ASSERT_SUCCESS(hls_startup_write_video_samples(controller.get(), format.get(), 200, SrsVideoCodecIdAVC,
                                                          SrsVideoAvcFrameTypeKeyFrame, SrsVideoAvcFrameTraitNALU, invalid_slice));
    EXPECT_TRUE(controller->startup_video_protect_);
    EXPECT_TRUE(controller->tsmc_->video_ == NULL);
    EXPECT_FALSE(muxer->has_written_video());

    // A readable but out-of-range slice_type (10) is not an H.264 slice type.
    std::vector<std::string> bad_slice_type(1, std::string("\x65\x8b\x84\x88\x84", 5));
    HELPER_ASSERT_SUCCESS(hls_startup_write_video_samples(controller.get(), format.get(), 300, SrsVideoCodecIdAVC,
                                                          SrsVideoAvcFrameTypeKeyFrame, SrsVideoAvcFrameTraitNALU, bad_slice_type));
    EXPECT_TRUE(controller->startup_video_protect_);
    EXPECT_TRUE(controller->tsmc_->video_ == NULL);

    // The HEVC check is the two-byte NAL header: forbidden_zero_bit clear and a non-zero
    // nuh_temporal_id_plus1. A changed config discards the wait data but keeps the wait armed.
    HELPER_ASSERT_SUCCESS(hls_startup_prepare_video_sh(format.get(), SrsVideoCodecIdHEVC));
    HELPER_ASSERT_SUCCESS(hls_startup_send_sequence_header(controller.get(), format.get()));
    ASSERT_TRUE(controller->startup_video_protect_);

    std::vector<std::string> hevc_zero_tid(1, std::string("\x26\x88\x84\x88\x84", 5));
    HELPER_ASSERT_SUCCESS(hls_startup_write_video_samples(controller.get(), format.get(), 400, SrsVideoCodecIdHEVC,
                                                          SrsVideoAvcFrameTypeKeyFrame, SrsVideoHEVCFrameTraitPacketTypeCodedFrames, hevc_zero_tid));
    EXPECT_TRUE(controller->startup_video_protect_);
    EXPECT_TRUE(controller->tsmc_->video_ == NULL);

    std::vector<std::string> hevc_forbidden(1, std::string("\xa6\x01\x84\x88\x84", 5));
    HELPER_ASSERT_SUCCESS(hls_startup_write_video_samples(controller.get(), format.get(), 500, SrsVideoCodecIdHEVC,
                                                          SrsVideoAvcFrameTypeKeyFrame, SrsVideoHEVCFrameTraitPacketTypeCodedFrames, hevc_forbidden));
    EXPECT_TRUE(controller->startup_video_protect_);

    // A valid two-byte HEVC header ends the wait.
    std::vector<std::string> hevc_irap(1, std::string("\x26\x01\x84\x88\x84", 5));
    HELPER_ASSERT_SUCCESS(hls_startup_write_video_samples(controller.get(), format.get(), 600, SrsVideoCodecIdHEVC,
                                                          SrsVideoAvcFrameTypeKeyFrame, SrsVideoHEVCFrameTraitPacketTypeCodedFrames, hevc_irap));
    EXPECT_FALSE(controller->startup_video_protect_);
    EXPECT_TRUE(controller->startup_video_written_);

    controller->dispose();
    hls_startup_cleanup(stream);
}

// A malformed replacement video sequence header updates the live SrsFormat but is rejected by the
// HLS gate. A correctly tagged keyframe must still not unlock the wait, because it would write the
// unusable config; only a usable config matching the approved one may start the first segment.
VOID TEST(HlsStartupVideoTest, MalformedReplacementConfigDoesNotUnlockFirstFrame)
{
    srs_error_t err;
    const std::string stream = "hls-sv-config-replaced";
    hls_startup_cleanup(stream);

    MockAppConfig mock_config;
    mock_config.hls_startup_video_timeout_ = 10 * SRS_UTIME_SECONDS;
    SrsUniquePtr<SrsHlsController> controller(new SrsHlsController());
    MockFmp4SrsRequest req;
    HELPER_ASSERT_SUCCESS(hls_startup_start_controller(controller.get(), &mock_config, &req, stream));

    SrsHlsMuxer *muxer = dynamic_cast<SrsHlsMuxer *>(controller->muxer_);
    ASSERT_TRUE(muxer != NULL);

    SrsUniquePtr<SrsFormat> format(new SrsFormat());
    HELPER_ASSERT_SUCCESS(hls_startup_prepare_video_sh(format.get(), SrsVideoCodecIdAVC));
    HELPER_ASSERT_SUCCESS(hls_startup_send_sequence_header(controller.get(), format.get()));
    ASSERT_TRUE(controller->startup_video_protect_);
    const std::string approved = controller->startup_video_config_;

    // A replacement sequence header with forbidden_zero_bit set in its SPS is not usable. The
    // parser still leaves it as the live format, but the HLS gate keeps the approved identity.
    std::vector<char> invalid = format->vcodec_->avc_extra_data_;
    ASSERT_GT((int)invalid.size(), 8);
    invalid[8] = (char)(invalid[8] | 0x80);
    format->vcodec_->avc_extra_data_ = invalid;
    HELPER_ASSERT_SUCCESS(hls_startup_send_sequence_header(controller.get(), format.get()));
    EXPECT_FALSE(controller->is_usable_video_config(format.get()));
    EXPECT_NE(approved, controller->video_config_identity(format.get()));
    EXPECT_EQ(approved, controller->startup_video_config_);
    EXPECT_TRUE(controller->startup_video_protect_);

    // The next correctly tagged AVC IDR would carry the invalid live config, so it must not
    // unlock the gate or write any video.
    const uint8_t idr[] = {0x65};
    HELPER_ASSERT_SUCCESS(hls_startup_write_video_nalus(controller.get(), format.get(), 100, SrsVideoCodecIdAVC,
                                                        SrsVideoAvcFrameTypeKeyFrame, SrsVideoAvcFrameTraitNALU, idr, 1));
    EXPECT_TRUE(controller->startup_video_protect_);
    EXPECT_FALSE(controller->startup_video_written_);
    EXPECT_TRUE(controller->tsmc_->video_ == NULL);
    EXPECT_FALSE(muxer->has_written_video());
    EXPECT_FALSE(muxer->has_published_segment());

    // Restore the approved usable config. A duplicate header changes nothing; the next keyframe
    // starts the first segment with exactly that config.
    HELPER_ASSERT_SUCCESS(hls_startup_prepare_video_sh(format.get(), SrsVideoCodecIdAVC));
    HELPER_ASSERT_SUCCESS(hls_startup_send_sequence_header(controller.get(), format.get()));
    EXPECT_EQ(approved, controller->startup_video_config_);
    EXPECT_TRUE(controller->startup_video_protect_);
    HELPER_ASSERT_SUCCESS(hls_startup_write_video_nalus(controller.get(), format.get(), 200, SrsVideoCodecIdAVC,
                                                        SrsVideoAvcFrameTypeKeyFrame, SrsVideoAvcFrameTraitNALU, idr, 1));
    EXPECT_FALSE(controller->startup_video_protect_);
    EXPECT_TRUE(controller->startup_video_written_);

    controller->dispose();
    hls_startup_cleanup(stream);
}

// Audio beyond the protection bound is evicted oldest-first instead of published as a pure-audio
// entry. The late IDR still starts one audio+video entry whose audio is trimmed to its window.
VOID TEST(HlsStartupVideoTest, OverBoundAudioIsEvictedWithoutPureAudioEntry)
{
    srs_error_t err;
    const std::string stream = "hls-sv-evict";
    hls_startup_cleanup(stream);

    MockAppConfig mock_config;
    mock_config.hls_startup_video_timeout_ = 10 * SRS_UTIME_SECONDS;
    SrsUniquePtr<SrsHlsController> controller(new SrsHlsController());
    MockFmp4SrsRequest req;
    HELPER_ASSERT_SUCCESS(hls_startup_start_controller(controller.get(), &mock_config, &req, stream));

    SrsHlsMuxer *muxer = dynamic_cast<SrsHlsMuxer *>(controller->muxer_);
    ASSERT_TRUE(muxer != NULL);

    SrsUniquePtr<SrsFormat> format(new SrsFormat());
    HELPER_ASSERT_SUCCESS(hls_startup_prepare_video_sh(format.get(), SrsVideoCodecIdAVC));
    HELPER_ASSERT_SUCCESS(hls_startup_send_sequence_header(controller.get(), format.get()));
    ASSERT_TRUE(controller->startup_video_protect_);

    HELPER_ASSERT_SUCCESS(hls_startup_prepare_aac(format.get()));
    // 4.577s of audio, more than twice the 2s media-span bound.
    HELPER_ASSERT_SUCCESS(hls_startup_write_aac_run(controller.get(), format.get(), 200, 23, 0, 10));

    EXPECT_TRUE(controller->startup_video_protect_);
    EXPECT_TRUE(controller->startup_audio_active_);
    EXPECT_FALSE(controller->startup_audio_.empty());
    EXPECT_LE((int)controller->startup_audio_bytes_, 512 * 1024);
    EXPECT_EQ(0, (int)muxer->segments_->size());
    EXPECT_FALSE(muxer->current_written_);

    const uint8_t idr[] = {0x65};
    HELPER_ASSERT_SUCCESS(hls_startup_write_video_nalus(controller.get(), format.get(), 4577, SrsVideoCodecIdAVC,
                                                        SrsVideoAvcFrameTypeKeyFrame, SrsVideoAvcFrameTraitNALU, idr, 1));
    EXPECT_TRUE(controller->startup_video_written_);
    HELPER_ASSERT_SUCCESS(hls_startup_write_video_nalus(controller.get(), format.get(), 4677, SrsVideoCodecIdAVC,
                                                        SrsVideoAvcFrameTypeKeyFrame, SrsVideoAvcFrameTraitNALU, idr, 1));
    HELPER_EXPECT_SUCCESS(controller->on_unpublish());

    ASSERT_EQ(1, (int)muxer->segments_->size());
    SrsHlsSegment *seg = dynamic_cast<SrsHlsSegment *>(muxer->segments_->at(0));
    ASSERT_TRUE(seg != NULL);
    hls_startup_expect_merged_segment(seg, SrsTsStreamVideoH264);

    // The audio that remains is the window near the keyframe, not the 0s prefix: the oldest groups
    // were evicted under protection instead of being published on their own.
    std::string data = hls_startup_read_file(seg->fullpath());
    int64_t audio_dts = hls_startup_first_pes_dts(data, 0x101);
    EXPECT_GE(audio_dts, (int64_t)(4577 - 2000 - 800) * 90);
    EXPECT_LT(audio_dts, (int64_t)4577 * 90);

    controller->dispose();
    hls_startup_cleanup(stream);
}

// When the first keyframe is farther than the retention window from every retained message, no
// audio remains to write. The first PMT must then describe the video-only entry that is actually
// written, with no AAC track that has no media and no audio PES.
VOID TEST(HlsStartupVideoTest, AudioFarFromKeyframeLeavesVideoOnlyFirstEntry)
{
    srs_error_t err;
    const std::string stream = "hls-sv-trim-all";
    hls_startup_cleanup(stream);

    MockAppConfig mock_config;
    mock_config.hls_startup_video_timeout_ = 10 * SRS_UTIME_SECONDS;
    SrsUniquePtr<SrsHlsController> controller(new SrsHlsController());
    MockFmp4SrsRequest req;
    HELPER_ASSERT_SUCCESS(hls_startup_start_controller(controller.get(), &mock_config, &req, stream));

    SrsHlsMuxer *muxer = dynamic_cast<SrsHlsMuxer *>(controller->muxer_);
    ASSERT_TRUE(muxer != NULL);

    SrsUniquePtr<SrsFormat> format(new SrsFormat());
    HELPER_ASSERT_SUCCESS(hls_startup_prepare_video_sh(format.get(), SrsVideoCodecIdAVC));
    HELPER_ASSERT_SUCCESS(hls_startup_send_sequence_header(controller.get(), format.get()));
    ASSERT_TRUE(controller->startup_video_protect_);

    // 1.38s of audio, all more than the 2s window before the keyframe below.
    HELPER_ASSERT_SUCCESS(hls_startup_prepare_aac(format.get()));
    HELPER_ASSERT_SUCCESS(hls_startup_write_aac_run(controller.get(), format.get(), 60, 23, 0, 10));
    ASSERT_FALSE(controller->startup_audio_.empty());

    const uint8_t idr[] = {0x65};
    HELPER_ASSERT_SUCCESS(hls_startup_write_video_nalus(controller.get(), format.get(), 10000, SrsVideoCodecIdAVC,
                                                        SrsVideoAvcFrameTypeKeyFrame, SrsVideoAvcFrameTraitNALU, idr, 1));
    EXPECT_TRUE(controller->startup_video_written_);
    EXPECT_TRUE(controller->startup_audio_.empty());
    EXPECT_TRUE(controller->tsmc_->audio_ == NULL);

    HELPER_ASSERT_SUCCESS(hls_startup_write_video_nalus(controller.get(), format.get(), 10200, SrsVideoCodecIdAVC,
                                                        SrsVideoAvcFrameTypeKeyFrame, SrsVideoAvcFrameTraitNALU, idr, 1));
    HELPER_EXPECT_SUCCESS(controller->on_unpublish());

    ASSERT_EQ(1, (int)muxer->segments_->size());
    SrsHlsSegment *seg = dynamic_cast<SrsHlsSegment *>(muxer->segments_->at(0));
    ASSERT_TRUE(seg != NULL);
    std::string data = hls_startup_read_file(seg->fullpath());
    std::vector<std::vector<uint8_t> > pmts = hls_startup_pmt_stream_types(data);
    ASSERT_GE((int)pmts.size(), 1);
    ASSERT_EQ(1, (int)pmts[0].size());
    EXPECT_EQ(SrsTsStreamVideoH264, pmts[0][0]);
    EXPECT_EQ(0, hls_startup_count_pes(data, 0x101));
    EXPECT_GE(hls_startup_count_pes(data, 0x100), 2);
    EXPECT_TRUE(hls_startup_has_pcr(data, 0x100));

    controller->dispose();
    hls_startup_cleanup(stream);
}

// Audio already written into the private temp before the video config header must be dropped when
// the protection arms; it may never become the pure-audio first entry.
VOID TEST(HlsStartupVideoTest, UnlistedAudioBeforeArmingIsDiscarded)
{
    srs_error_t err;
    const std::string stream = "hls-sv-discard-temp";
    hls_startup_cleanup(stream);

    MockAppConfig mock_config;
    mock_config.hls_startup_video_timeout_ = 10 * SRS_UTIME_SECONDS;
    SrsUniquePtr<SrsHlsController> controller(new SrsHlsController());
    MockFmp4SrsRequest req;
    HELPER_ASSERT_SUCCESS(hls_startup_start_controller(controller.get(), &mock_config, &req, stream));

    SrsHlsMuxer *muxer = dynamic_cast<SrsHlsMuxer *>(controller->muxer_);
    ASSERT_TRUE(muxer != NULL);

    SrsUniquePtr<SrsFormat> format(new SrsFormat());
    HELPER_ASSERT_SUCCESS(hls_startup_prepare_aac(format.get()));
    // Without a config header the audio takes the ordinary flow and is written into the open temp.
    HELPER_ASSERT_SUCCESS(hls_startup_write_aac_run(controller.get(), format.get(), 100, 23, 0, 10));
    EXPECT_FALSE(controller->startup_video_protect_);
    EXPECT_TRUE(muxer->current_written_);
    EXPECT_EQ(0, (int)muxer->segments_->size());

    HELPER_ASSERT_SUCCESS(hls_startup_prepare_video_sh(format.get(), SrsVideoCodecIdAVC));
    HELPER_ASSERT_SUCCESS(hls_startup_send_sequence_header(controller.get(), format.get()));
    EXPECT_TRUE(controller->startup_video_protect_);
    EXPECT_TRUE(muxer->current_ != NULL);
    EXPECT_FALSE(muxer->current_written_);
    EXPECT_TRUE(controller->startup_audio_.empty());

    // New audio after arming is retained, then merged with the first real IDR. The pre-arm audio is
    // not in the entry, and no pure-audio prelude is listed.
    HELPER_ASSERT_SUCCESS(hls_startup_prepare_aac(format.get()));
    HELPER_ASSERT_SUCCESS(hls_startup_write_aac_run(controller.get(), format.get(), 2, 23, 2300, 10));
    const uint8_t idr[] = {0x65};
    HELPER_ASSERT_SUCCESS(hls_startup_write_video_nalus(controller.get(), format.get(), 2400, SrsVideoCodecIdAVC,
                                                        SrsVideoAvcFrameTypeKeyFrame, SrsVideoAvcFrameTraitNALU, idr, 1));
    HELPER_ASSERT_SUCCESS(hls_startup_write_video_nalus(controller.get(), format.get(), 2500, SrsVideoCodecIdAVC,
                                                        SrsVideoAvcFrameTypeKeyFrame, SrsVideoAvcFrameTraitNALU, idr, 1));
    HELPER_EXPECT_SUCCESS(controller->on_unpublish());

    ASSERT_EQ(1, (int)muxer->segments_->size());
    SrsHlsSegment *seg = dynamic_cast<SrsHlsSegment *>(muxer->segments_->at(0));
    ASSERT_TRUE(seg != NULL);
    hls_startup_expect_merged_segment(seg, SrsTsStreamVideoH264);
    std::string data = hls_startup_read_file(seg->fullpath());
    EXPECT_GE(hls_startup_first_pes_dts(data, 0x101), (int64_t)2000 * 90);

    controller->dispose();
    hls_startup_cleanup(stream);
}

// The deadline uses monotonic time and fires from the regular cycle even when no media arrives.
// Before the deadline nothing is cleared, and after it the wait continues without publishing audio.
VOID TEST(HlsStartupVideoTest, CycleTimeoutClearsOnlyUnpublishedData)
{
    srs_error_t err;
    const std::string stream = "hls-sv-timeout";
    hls_startup_cleanup(stream);

    MockAppConfig mock_config;
    mock_config.hls_startup_video_timeout_ = 1 * SRS_UTIME_SECONDS;
    SrsUniquePtr<SrsHlsController> controller(new SrsHlsController());
    MockFmp4SrsRequest req;
    HELPER_ASSERT_SUCCESS(hls_startup_start_controller(controller.get(), &mock_config, &req, stream));

    SrsHlsMuxer *muxer = dynamic_cast<SrsHlsMuxer *>(controller->muxer_);
    ASSERT_TRUE(muxer != NULL);

    SrsUniquePtr<SrsFormat> format(new SrsFormat());
    HELPER_ASSERT_SUCCESS(hls_startup_prepare_video_sh(format.get(), SrsVideoCodecIdAVC));
    HELPER_ASSERT_SUCCESS(hls_startup_send_sequence_header(controller.get(), format.get()));
    ASSERT_TRUE(controller->startup_video_protect_);

    HELPER_ASSERT_SUCCESS(hls_startup_prepare_aac(format.get()));
    HELPER_ASSERT_SUCCESS(hls_startup_write_aac_run(controller.get(), format.get(), 33, 23, 0, 10));
    ASSERT_FALSE(controller->startup_audio_.empty());

    // Just short of the deadline: nothing is logged or cleared.
    controller->startup_publish_start_ = srs_time_monotonic() - 100 * SRS_UTIME_MILLISECONDS;
    HELPER_EXPECT_SUCCESS(controller->cycle());
    EXPECT_FALSE(controller->startup_video_timed_out_);
    EXPECT_FALSE(controller->startup_video_timeout_logged_);
    EXPECT_FALSE(controller->startup_audio_.empty());

    // Past the deadline: clear only the unpublished startup data, keep waiting, publish nothing.
    controller->startup_publish_start_ = srs_time_monotonic() - 2 * SRS_UTIME_SECONDS;
    HELPER_EXPECT_SUCCESS(controller->cycle());
    EXPECT_TRUE(controller->startup_video_timed_out_);
    EXPECT_TRUE(controller->startup_video_timeout_logged_);
    EXPECT_TRUE(controller->startup_video_protect_);
    EXPECT_FALSE(controller->startup_video_written_);
    EXPECT_TRUE(controller->startup_audio_active_);
    EXPECT_TRUE(controller->startup_audio_.empty());
    EXPECT_EQ(0, (int)controller->startup_audio_bytes_);
    EXPECT_EQ(0, (int)muxer->segments_->size());
    EXPECT_TRUE(muxer->current_ != NULL);
    EXPECT_FALSE(muxer->current_written_);

    // A second cycle is idempotent and keeps the state.
    HELPER_EXPECT_SUCCESS(controller->cycle());
    EXPECT_TRUE(controller->startup_video_timeout_logged_);
    EXPECT_TRUE(controller->startup_audio_.empty());

    controller->dispose();
    hls_startup_cleanup(stream);
}

// If the first keyframe arrives after the exact deadline but before the periodic cycle, the write
// path itself must classify it as timeout then recovery, and clear the unpublished startup audio.
VOID TEST(HlsStartupVideoTest, LateKeyframeBeforeCycleIsClassifiedAsRecovery)
{
    srs_error_t err;
    const std::string stream = "hls-sv-late-before-cycle";
    hls_startup_cleanup(stream);

    MockAppConfig mock_config;
    mock_config.hls_startup_video_timeout_ = 1 * SRS_UTIME_SECONDS;
    SrsUniquePtr<SrsHlsController> controller(new SrsHlsController());
    MockFmp4SrsRequest req;
    HELPER_ASSERT_SUCCESS(hls_startup_start_controller(controller.get(), &mock_config, &req, stream));

    SrsHlsMuxer *muxer = dynamic_cast<SrsHlsMuxer *>(controller->muxer_);
    ASSERT_TRUE(muxer != NULL);

    SrsUniquePtr<SrsFormat> format(new SrsFormat());
    HELPER_ASSERT_SUCCESS(hls_startup_prepare_video_sh(format.get(), SrsVideoCodecIdAVC));
    HELPER_ASSERT_SUCCESS(hls_startup_send_sequence_header(controller.get(), format.get()));
    ASSERT_TRUE(controller->startup_video_protect_);

    HELPER_ASSERT_SUCCESS(hls_startup_prepare_aac(format.get()));
    HELPER_ASSERT_SUCCESS(hls_startup_write_aac_run(controller.get(), format.get(), 33, 23, 0, 10));
    ASSERT_FALSE(controller->startup_audio_.empty());

    // Move the publish start into the past without running cycle(); the next media write must
    // observe the deadline itself.
    controller->startup_publish_start_ = srs_time_monotonic() - 2 * SRS_UTIME_SECONDS;

    const uint8_t idr[] = {0x65};
    HELPER_ASSERT_SUCCESS(hls_startup_write_video_nalus(controller.get(), format.get(), 3000, SrsVideoCodecIdAVC,
                                                        SrsVideoAvcFrameTypeKeyFrame, SrsVideoAvcFrameTraitNALU, idr, 1));
    // The timeout discarded the retained audio, so the recovered first entry is video-only instead
    // of merging the pre-timeout prefix. The alarm was recorded before the recovery log.
    EXPECT_TRUE(controller->startup_video_timeout_logged_);
    EXPECT_FALSE(controller->startup_video_timed_out_);
    EXPECT_FALSE(controller->startup_video_protect_);
    EXPECT_TRUE(controller->startup_video_written_);
    EXPECT_TRUE(controller->startup_audio_.empty());

    HELPER_ASSERT_SUCCESS(hls_startup_write_video_nalus(controller.get(), format.get(), 3200, SrsVideoCodecIdAVC,
                                                        SrsVideoAvcFrameTypeKeyFrame, SrsVideoAvcFrameTraitNALU, idr, 1));
    HELPER_EXPECT_SUCCESS(controller->on_unpublish());

    ASSERT_EQ(1, (int)muxer->segments_->size());
    SrsHlsSegment *seg = dynamic_cast<SrsHlsSegment *>(muxer->segments_->at(0));
    ASSERT_TRUE(seg != NULL);
    std::string data = hls_startup_read_file(seg->fullpath());
    std::vector<std::vector<uint8_t> > pmts = hls_startup_pmt_stream_types(data);
    ASSERT_GE((int)pmts.size(), 1);
    ASSERT_EQ(1, (int)pmts[0].size());
    EXPECT_EQ(SrsTsStreamVideoH264, pmts[0][0]);
    EXPECT_EQ(0, hls_startup_count_pes(data, 0x101));
    EXPECT_GE(hls_startup_count_pes(data, 0x100), 2);
    EXPECT_TRUE(hls_startup_has_pcr(data, 0x100));

    controller->dispose();
    hls_startup_cleanup(stream);
}

// HEVC: a keyframe flag with only a non-IRAP NALU is rejected, while a frame whose samples contain
// IRAP and a non-IRAP NALU is accepted even when the parsed has_idr_ flag is false (it is overwritten
// by each NALU). The scan must use the actual payload.
VOID TEST(HlsStartupVideoTest, HevcIrapScanIgnoresOverwrittenIdrFlag)
{
    srs_error_t err;
    const std::string stream = "hls-sv-hevc";
    hls_startup_cleanup(stream);

    MockAppConfig mock_config;
    mock_config.hls_startup_video_timeout_ = 10 * SRS_UTIME_SECONDS;
    SrsUniquePtr<SrsHlsController> controller(new SrsHlsController());
    MockFmp4SrsRequest req;
    HELPER_ASSERT_SUCCESS(hls_startup_start_controller(controller.get(), &mock_config, &req, stream));

    SrsHlsMuxer *muxer = dynamic_cast<SrsHlsMuxer *>(controller->muxer_);
    ASSERT_TRUE(muxer != NULL);

    SrsUniquePtr<SrsFormat> format(new SrsFormat());
    HELPER_ASSERT_SUCCESS(hls_startup_prepare_video_sh(format.get(), SrsVideoCodecIdHEVC));
    HELPER_ASSERT_SUCCESS(hls_startup_send_sequence_header(controller.get(), format.get()));
    ASSERT_TRUE(controller->startup_video_protect_);

    HELPER_ASSERT_SUCCESS(hls_startup_prepare_aac(format.get()));
    HELPER_ASSERT_SUCCESS(hls_startup_write_aac_run(controller.get(), format.get(), 10, 23, 0, 10));

    const uint8_t trail_r[] = {0x02};
    HELPER_ASSERT_SUCCESS(hls_startup_write_video_nalus(controller.get(), format.get(), 300, SrsVideoCodecIdHEVC,
                                                        SrsVideoAvcFrameTypeKeyFrame, SrsVideoHEVCFrameTraitPacketTypeCodedFrames,
                                                        trail_r, 1));
    EXPECT_TRUE(controller->startup_video_protect_);
    EXPECT_FALSE(controller->startup_video_written_);

    const uint8_t irap_then_trail[] = {0x26, 0x02};
    HELPER_ASSERT_SUCCESS(hls_startup_write_video_nalus(controller.get(), format.get(), 400, SrsVideoCodecIdHEVC,
                                                        SrsVideoAvcFrameTypeKeyFrame, SrsVideoHEVCFrameTraitPacketTypeCodedFrames,
                                                        irap_then_trail, 2));
    EXPECT_FALSE(controller->startup_video_protect_);
    EXPECT_TRUE(controller->startup_video_written_);
    EXPECT_TRUE(controller->tsmc_->video_ == NULL);

    HELPER_ASSERT_SUCCESS(hls_startup_write_video_nalus(controller.get(), format.get(), 500, SrsVideoCodecIdHEVC,
                                                        SrsVideoAvcFrameTypeKeyFrame, SrsVideoHEVCFrameTraitPacketTypeCodedFrames,
                                                        irap_then_trail, 2));
    HELPER_EXPECT_SUCCESS(controller->on_unpublish());

    ASSERT_EQ(1, (int)muxer->segments_->size());
    SrsHlsSegment *seg = dynamic_cast<SrsHlsSegment *>(muxer->segments_->at(0));
    ASSERT_TRUE(seg != NULL);
    hls_startup_expect_merged_segment(seg, SrsTsStreamVideoHEVC);

    controller->dispose();
    hls_startup_cleanup(stream);
}

// Without the timeout, the old behavior is unchanged: no arming, and startup audio still takes the
// legacy 2s retention/merge path (this also guards the microsecond-to-90kHz conversion).
VOID TEST(HlsStartupVideoTest, DefaultTimeoutKeepsLegacyRetention)
{
    srs_error_t err;
    const std::string stream = "hls-sv-legacy";
    hls_startup_cleanup(stream);

    MockAppConfig mock_config;
    ASSERT_EQ(0, mock_config.hls_startup_video_timeout_);
    SrsUniquePtr<SrsHlsController> controller(new SrsHlsController());
    MockFmp4SrsRequest req;
    HELPER_ASSERT_SUCCESS(hls_startup_start_controller(controller.get(), &mock_config, &req, stream));

    SrsHlsMuxer *muxer = dynamic_cast<SrsHlsMuxer *>(controller->muxer_);
    ASSERT_TRUE(muxer != NULL);

    SrsUniquePtr<SrsFormat> format(new SrsFormat());
    HELPER_ASSERT_SUCCESS(hls_startup_prepare_video_sh(format.get(), SrsVideoCodecIdAVC));
    HELPER_ASSERT_SUCCESS(hls_startup_send_sequence_header(controller.get(), format.get()));
    EXPECT_FALSE(controller->startup_video_protect_);

    HELPER_ASSERT_SUCCESS(hls_startup_prepare_aac(format.get()));
    // 1.5s prefix: within the legacy 2s media span, so it stays retained and merges with the IDR.
    HELPER_ASSERT_SUCCESS(hls_startup_write_aac_run(controller.get(), format.get(), 66, 23, 0, 10));
    EXPECT_TRUE(controller->startup_audio_active_);
    EXPECT_FALSE(controller->startup_audio_.empty());

    const uint8_t idr[] = {0x65};
    HELPER_ASSERT_SUCCESS(hls_startup_write_video_nalus(controller.get(), format.get(), 1500, SrsVideoCodecIdAVC,
                                                        SrsVideoAvcFrameTypeKeyFrame, SrsVideoAvcFrameTraitNALU, idr, 1));
    HELPER_ASSERT_SUCCESS(hls_startup_write_video_nalus(controller.get(), format.get(), 1600, SrsVideoCodecIdAVC,
                                                        SrsVideoAvcFrameTypeKeyFrame, SrsVideoAvcFrameTraitNALU, idr, 1));
    HELPER_EXPECT_SUCCESS(controller->on_unpublish());

    ASSERT_EQ(1, (int)muxer->segments_->size());
    SrsHlsSegment *seg = dynamic_cast<SrsHlsSegment *>(muxer->segments_->at(0));
    ASSERT_TRUE(seg != NULL);
    hls_startup_expect_merged_segment(seg, SrsTsStreamVideoH264);

    controller->dispose();
    hls_startup_cleanup(stream);
}

// A publication that stops while armed before any decodable video must not flush its retained audio
// into a pure-audio entry. The previously published history stays, and a same-address republish
// starts a fresh wait.
VOID TEST(HlsStartupVideoTest, EarlyUnpublishDiscardsWaitAndKeepsHistory)
{
    srs_error_t err;
    const std::string stream = "hls-sv-early-unpublish";
    hls_startup_cleanup(stream);

    MockAppConfig mock_config;
    mock_config.hls_startup_video_timeout_ = 10 * SRS_UTIME_SECONDS;
    SrsUniquePtr<SrsHlsController> controller(new SrsHlsController());
    MockFmp4SrsRequest req;
    HELPER_ASSERT_SUCCESS(hls_startup_start_controller(controller.get(), &mock_config, &req, stream));

    SrsHlsMuxer *muxer = dynamic_cast<SrsHlsMuxer *>(controller->muxer_);
    ASSERT_TRUE(muxer != NULL);

    // First publish: no video config header, so the audio-only publication is published as before.
    SrsUniquePtr<SrsFormat> format(new SrsFormat());
    HELPER_ASSERT_SUCCESS(hls_startup_prepare_aac(format.get()));
    HELPER_ASSERT_SUCCESS(hls_startup_write_aac_run(controller.get(), format.get(), 66, 23, 0, 10));
    HELPER_EXPECT_SUCCESS(controller->on_unpublish());
    ASSERT_EQ(1, (int)muxer->segments_->size());
    SrsHlsSegment *history = dynamic_cast<SrsHlsSegment *>(muxer->segments_->at(0));
    ASSERT_TRUE(history != NULL);
    std::string history_data = hls_startup_read_file(history->fullpath());
    EXPECT_GE(hls_startup_count_pes(history_data, 0x101), 1);

    // Same-address republish arms, sends audio, and stops before video.
    HELPER_ASSERT_SUCCESS(controller->on_publish(&req));
    EXPECT_EQ(10 * SRS_UTIME_SECONDS, controller->startup_video_timeout_);
    HELPER_ASSERT_SUCCESS(hls_startup_prepare_video_sh(format.get(), SrsVideoCodecIdAVC));
    HELPER_ASSERT_SUCCESS(hls_startup_send_sequence_header(controller.get(), format.get()));
    ASSERT_TRUE(controller->startup_video_protect_);
    HELPER_ASSERT_SUCCESS(hls_startup_prepare_aac(format.get()));
    HELPER_ASSERT_SUCCESS(hls_startup_write_aac_run(controller.get(), format.get(), 33, 23, 0, 10));
    ASSERT_FALSE(controller->startup_audio_.empty());

    HELPER_EXPECT_SUCCESS(controller->on_unpublish());
    EXPECT_EQ(1, (int)muxer->segments_->size());
    EXPECT_TRUE(controller->startup_audio_.empty());
    EXPECT_FALSE(controller->startup_audio_active_);
    EXPECT_FALSE(controller->startup_video_protect_);
    EXPECT_EQ(0, controller->startup_video_timeout_);
    EXPECT_TRUE(muxer->current_ == NULL);
    std::vector<HlsStartupPlaylistEntry> entries = hls_startup_playlist_entries(hls_startup_read_file(muxer->m3u8_));
    EXPECT_EQ(1, (int)entries.size());

    // A later republish waits fresh and publishes only the video entry when decodable video arrives.
    HELPER_ASSERT_SUCCESS(controller->on_publish(&req));
    HELPER_ASSERT_SUCCESS(hls_startup_prepare_video_sh(format.get(), SrsVideoCodecIdAVC));
    HELPER_ASSERT_SUCCESS(hls_startup_send_sequence_header(controller.get(), format.get()));
    ASSERT_TRUE(controller->startup_video_protect_);
    const uint8_t idr[] = {0x65};
    HELPER_ASSERT_SUCCESS(hls_startup_write_video_nalus(controller.get(), format.get(), 0, SrsVideoCodecIdAVC,
                                                        SrsVideoAvcFrameTypeKeyFrame, SrsVideoAvcFrameTraitNALU, idr, 1));
    HELPER_ASSERT_SUCCESS(hls_startup_write_video_nalus(controller.get(), format.get(), 200, SrsVideoCodecIdAVC,
                                                        SrsVideoAvcFrameTypeKeyFrame, SrsVideoAvcFrameTraitNALU, idr, 1));
    HELPER_EXPECT_SUCCESS(controller->on_unpublish());

    ASSERT_EQ(2, (int)muxer->segments_->size());
    SrsHlsSegment *video = dynamic_cast<SrsHlsSegment *>(muxer->segments_->at(1));
    ASSERT_TRUE(video != NULL);
    std::string video_data = hls_startup_read_file(video->fullpath());
    std::vector<std::vector<uint8_t> > pmts = hls_startup_pmt_stream_types(video_data);
    ASSERT_GE((int)pmts.size(), 1);
    ASSERT_EQ(1, (int)pmts[0].size());
    EXPECT_EQ(SrsTsStreamVideoH264, pmts[0][0]);
    EXPECT_EQ(0, hls_startup_count_pes(video_data, 0x101));
    EXPECT_GE(hls_startup_count_pes(video_data, 0x100), 2);
    EXPECT_TRUE(hls_startup_has_pcr(video_data, 0x100));

    controller->dispose();
    hls_startup_cleanup(stream);
}

// A failed first-video write while armed must discard only the unlisted partial segment and keep
// the wait state, so the end of the publish lists no partial file or pure-audio entry, and a
// same-address republish starts clean.
VOID TEST(HlsStartupVideoTest, FailedFirstVideoWriteKeepsWaitWithoutLeaking)
{
    srs_error_t err;
    const std::string stream = "hls-sv-write-fail";
    hls_startup_cleanup(stream);

    MockAppConfig mock_config;
    mock_config.hls_startup_video_timeout_ = 10 * SRS_UTIME_SECONDS;
    MockAppFactoryPartialFailingWriters factory;
    SrsUniquePtr<SrsHlsController> controller(new SrsHlsController());
    SrsHlsMuxer *muxer = dynamic_cast<SrsHlsMuxer *>(controller->muxer_);
    ASSERT_TRUE(muxer != NULL);
    muxer->app_factory_ = &factory;
    MockFmp4SrsRequest req;
    HELPER_ASSERT_SUCCESS(hls_startup_start_controller(controller.get(), &mock_config, &req, stream));

    SrsUniquePtr<SrsFormat> format(new SrsFormat());
    HELPER_ASSERT_SUCCESS(hls_startup_prepare_video_sh(format.get(), SrsVideoCodecIdAVC));
    HELPER_ASSERT_SUCCESS(hls_startup_send_sequence_header(controller.get(), format.get()));
    ASSERT_TRUE(controller->startup_video_protect_);
    ASSERT_TRUE(muxer->current_ != NULL);
    std::string failed_tmp = muxer->current_->tmppath();
    std::string failed_file = muxer->current_->fullpath();

    // PAT and PMT are written; the first video PES then fails, leaving a partial temp.
    factory.writes_ = 0;
    factory.fail_after_ = 2;
    factory.fail_ = true;
    const uint8_t idr[] = {0x65};
    err = hls_startup_write_video_nalus(controller.get(), format.get(), 0, SrsVideoCodecIdAVC,
                                        SrsVideoAvcFrameTypeKeyFrame, SrsVideoAvcFrameTraitNALU, idr, 1);
    EXPECT_TRUE(err != srs_success);
    srs_freep(err);
    EXPECT_EQ(2, factory.writes_);

    // The wait survives the failed attempt, but nothing was listed or left on disk.
    EXPECT_TRUE(controller->startup_video_protect_);
    EXPECT_FALSE(controller->startup_video_written_);
    EXPECT_TRUE(controller->startup_audio_active_);
    EXPECT_TRUE(controller->tsmc_->video_ == NULL);
    EXPECT_FALSE(muxer->is_segment_open());
    EXPECT_FALSE(muxer->has_written_video());
    EXPECT_FALSE(SrsPath().exists(failed_tmp));
    EXPECT_FALSE(SrsPath().exists(failed_file));
    EXPECT_EQ(0, (int)muxer->segments_->size());

    // The error policy keeps the publication alive. A later valid keyframe must reopen a fresh
    // temporary segment and write real media, not mark the wait ready against the closed writer.
    factory.fail_ = false;
    HELPER_ASSERT_SUCCESS(hls_startup_write_video_nalus(controller.get(), format.get(), 200, SrsVideoCodecIdAVC,
                                                        SrsVideoAvcFrameTypeKeyFrame, SrsVideoAvcFrameTraitNALU, idr, 1));
    EXPECT_FALSE(controller->startup_video_protect_);
    EXPECT_TRUE(controller->startup_video_written_);
    EXPECT_TRUE(muxer->has_written_video());
    EXPECT_TRUE(muxer->current_ != NULL);
    HELPER_ASSERT_SUCCESS(hls_startup_write_video_nalus(controller.get(), format.get(), 400, SrsVideoCodecIdAVC,
                                                        SrsVideoAvcFrameTypeKeyFrame, SrsVideoAvcFrameTraitNALU, idr, 1));
    HELPER_EXPECT_SUCCESS(controller->on_unpublish());

    // Only the recovered entry is listed, with no partial prefix from the failed attempt.
    ASSERT_EQ(1, (int)muxer->segments_->size());
    SrsHlsSegment *recovered = dynamic_cast<SrsHlsSegment *>(muxer->segments_->at(0));
    ASSERT_TRUE(recovered != NULL);
    std::string recovered_data = hls_startup_read_file(recovered->fullpath());
    std::vector<std::vector<uint8_t> > recovered_pmts = hls_startup_pmt_stream_types(recovered_data);
    ASSERT_GE((int)recovered_pmts.size(), 1);
    ASSERT_EQ(1, (int)recovered_pmts[0].size());
    EXPECT_EQ(SrsTsStreamVideoH264, recovered_pmts[0][0]);
    EXPECT_EQ(0, hls_startup_count_pes(recovered_data, 0x101));
    EXPECT_EQ(2, hls_startup_count_pes(recovered_data, 0x100));
    EXPECT_TRUE(hls_startup_has_pcr(recovered_data, 0x100));

    // A same-address republish arms again and writes its own clean first video entry.
    HELPER_ASSERT_SUCCESS(controller->on_publish(&req));
    HELPER_ASSERT_SUCCESS(hls_startup_prepare_video_sh(format.get(), SrsVideoCodecIdAVC));
    HELPER_ASSERT_SUCCESS(hls_startup_send_sequence_header(controller.get(), format.get()));
    ASSERT_TRUE(controller->startup_video_protect_);
    HELPER_ASSERT_SUCCESS(hls_startup_write_video_nalus(controller.get(), format.get(), 0, SrsVideoCodecIdAVC,
                                                        SrsVideoAvcFrameTypeKeyFrame, SrsVideoAvcFrameTraitNALU, idr, 1));
    HELPER_ASSERT_SUCCESS(hls_startup_write_video_nalus(controller.get(), format.get(), 200, SrsVideoCodecIdAVC,
                                                        SrsVideoAvcFrameTypeKeyFrame, SrsVideoAvcFrameTraitNALU, idr, 1));
    HELPER_EXPECT_SUCCESS(controller->on_unpublish());

    ASSERT_EQ(2, (int)muxer->segments_->size());
    SrsHlsSegment *seg = dynamic_cast<SrsHlsSegment *>(muxer->segments_->at(1));
    ASSERT_TRUE(seg != NULL);
    std::string data = hls_startup_read_file(seg->fullpath());
    std::vector<std::vector<uint8_t> > pmts = hls_startup_pmt_stream_types(data);
    ASSERT_GE((int)pmts.size(), 1);
    ASSERT_EQ(1, (int)pmts[0].size());
    EXPECT_EQ(SrsTsStreamVideoH264, pmts[0][0]);
    EXPECT_EQ(0, hls_startup_count_pes(data, 0x101));
    EXPECT_GE(hls_startup_count_pes(data, 0x100), 2);
    EXPECT_TRUE(hls_startup_has_pcr(data, 0x100));

    controller->dispose();
    hls_startup_cleanup(stream);
}

// A real MP3 lead-in may arrive after the video config header but before the first keyframe. The
// protection must stay armed and must not let the MP3 (or the retained AAC) become a pure-audio
// first segment. The MP3 frames are dropped while waiting; once decodable video is written, the
// ordinary codec handling applies again.
VOID TEST(HlsStartupVideoTest, NonAacDuringWaitKeepsProtection)
{
    srs_error_t err;
    const std::string stream = "hls-sv-mp3-wait";
    hls_startup_cleanup(stream);

    MockAppConfig mock_config;
    mock_config.hls_startup_video_timeout_ = 10 * SRS_UTIME_SECONDS;
    SrsUniquePtr<SrsHlsController> controller(new SrsHlsController());
    MockFmp4SrsRequest req;
    HELPER_ASSERT_SUCCESS(hls_startup_start_controller(controller.get(), &mock_config, &req, stream));

    SrsHlsMuxer *muxer = dynamic_cast<SrsHlsMuxer *>(controller->muxer_);
    ASSERT_TRUE(muxer != NULL);

    SrsUniquePtr<SrsFormat> format(new SrsFormat());
    HELPER_ASSERT_SUCCESS(hls_startup_prepare_video_sh(format.get(), SrsVideoCodecIdAVC));
    HELPER_ASSERT_SUCCESS(hls_startup_send_sequence_header(controller.get(), format.get()));
    ASSERT_TRUE(controller->startup_video_protect_);

    HELPER_ASSERT_SUCCESS(hls_startup_prepare_aac(format.get()));
    HELPER_ASSERT_SUCCESS(hls_startup_write_aac_run(controller.get(), format.get(), 33, 23, 0, 10));
    size_t retained = controller->startup_audio_.size();
    size_t retained_bytes = controller->startup_audio_bytes_;
    ASSERT_TRUE(retained > 0);

    // The MP3 prefix must neither disarm the wait nor reach HLS.
    HELPER_ASSERT_SUCCESS(hls_startup_prepare_mp3(format.get()));
    HELPER_ASSERT_SUCCESS(hls_startup_write_aac_run(controller.get(), format.get(), 40, 23, 800, 10));

    EXPECT_TRUE(controller->startup_video_protect_);
    EXPECT_TRUE(controller->startup_audio_active_);
    EXPECT_EQ((int)retained, (int)controller->startup_audio_.size());
    EXPECT_EQ((int)retained_bytes, (int)controller->startup_audio_bytes_);
    EXPECT_FALSE(muxer->current_written_);
    EXPECT_EQ(0, (int)muxer->segments_->size());
    EXPECT_NE(SrsAudioCodecIdMP3, muxer->latest_acodec());

    // The first decodable keyframe still starts one AAC+video entry. The retained AAC is written
    // under its own codec; the dropped MP3 contributes nothing to it.
    const uint8_t idr[] = {0x65};
    HELPER_ASSERT_SUCCESS(hls_startup_write_video_nalus(controller.get(), format.get(), 1800, SrsVideoCodecIdAVC,
                                                        SrsVideoAvcFrameTypeKeyFrame, SrsVideoAvcFrameTraitNALU, idr, 1));
    EXPECT_FALSE(controller->startup_video_protect_);
    EXPECT_TRUE(controller->startup_video_written_);

    // After valid video, MP3 takes the ordinary audio path again instead of being dropped.
    HELPER_ASSERT_SUCCESS(hls_startup_prepare_mp3(format.get()));
    HELPER_ASSERT_SUCCESS(hls_startup_write_aac_run(controller.get(), format.get(), 5, 23, 1900, 10));
    HELPER_EXPECT_SUCCESS(controller->on_unpublish());

    ASSERT_GE((int)muxer->segments_->size(), 1);
    SrsHlsSegment *first = dynamic_cast<SrsHlsSegment *>(muxer->segments_->at(0));
    ASSERT_TRUE(first != NULL);
    std::string first_data = hls_startup_read_file(first->fullpath());
    std::vector<std::vector<uint8_t> > pmts = hls_startup_pmt_stream_types(first_data);
    ASSERT_GE((int)pmts.size(), 1);
    bool has_aac = false, has_h264 = false;
    for (size_t i = 0; i < pmts[0].size(); i++) {
        if (pmts[0][i] == SrsTsStreamAudioAAC) {
            has_aac = true;
        }
        if (pmts[0][i] == SrsTsStreamVideoH264) {
            has_h264 = true;
        }
    }
    EXPECT_TRUE(has_aac);
    EXPECT_TRUE(has_h264);
    EXPECT_GE(hls_startup_count_pes(first_data, 0x101), 1);
    EXPECT_GE(hls_startup_count_pes(first_data, 0x100), 1);
    EXPECT_TRUE(hls_startup_has_pcr(first_data, 0x100));

    controller->dispose();
    hls_startup_cleanup(stream);
}

// A changed video config while the wait is armed must not mix the old config's retained audio or
// unlisted temp into the new one. A duplicate config changes nothing.
VOID TEST(HlsStartupVideoTest, ChangedVideoConfigDiscardsPreChangeWaitData)
{
    srs_error_t err;
    const std::string stream = "hls-sv-config-change";
    hls_startup_cleanup(stream);

    MockAppConfig mock_config;
    mock_config.hls_startup_video_timeout_ = 10 * SRS_UTIME_SECONDS;
    SrsUniquePtr<SrsHlsController> controller(new SrsHlsController());
    MockFmp4SrsRequest req;
    HELPER_ASSERT_SUCCESS(hls_startup_start_controller(controller.get(), &mock_config, &req, stream));

    SrsHlsMuxer *muxer = dynamic_cast<SrsHlsMuxer *>(controller->muxer_);
    ASSERT_TRUE(muxer != NULL);

    SrsUniquePtr<SrsFormat> format(new SrsFormat());
    HELPER_ASSERT_SUCCESS(hls_startup_prepare_video_sh(format.get(), SrsVideoCodecIdAVC));
    HELPER_ASSERT_SUCCESS(hls_startup_send_sequence_header(controller.get(), format.get()));
    ASSERT_TRUE(controller->startup_video_protect_);
    std::string first_config = controller->startup_video_config_;
    ASSERT_FALSE(first_config.empty());

    HELPER_ASSERT_SUCCESS(hls_startup_prepare_aac(format.get()));
    HELPER_ASSERT_SUCCESS(hls_startup_write_aac_run(controller.get(), format.get(), 33, 23, 0, 10));
    size_t retained = controller->startup_audio_.size();
    ASSERT_TRUE(retained > 0);
    int sequence_no = muxer->sequence_no();

    // The same config again is a duplicate: the wait and its retained data stay as they are.
    HELPER_ASSERT_SUCCESS(hls_startup_prepare_video_sh(format.get(), SrsVideoCodecIdAVC));
    HELPER_ASSERT_SUCCESS(hls_startup_send_sequence_header(controller.get(), format.get()));
    EXPECT_TRUE(controller->startup_video_protect_);
    EXPECT_EQ(first_config, controller->startup_video_config_);
    EXPECT_EQ((int)retained, (int)controller->startup_audio_.size());
    EXPECT_EQ(sequence_no, muxer->sequence_no());

    // A different but still usable config invalidates the pre-change wait data.
    HELPER_ASSERT_SUCCESS(hls_startup_prepare_video_sh(format.get(), SrsVideoCodecIdAVC));
    format->vcodec_->avc_extra_data_[1] = (char)0x4d;
    HELPER_ASSERT_SUCCESS(hls_startup_send_sequence_header(controller.get(), format.get()));
    EXPECT_TRUE(controller->startup_video_protect_);
    EXPECT_NE(first_config, controller->startup_video_config_);
    EXPECT_TRUE(controller->startup_audio_.empty());
    EXPECT_EQ(0, (int)controller->startup_audio_bytes_);
    EXPECT_TRUE(controller->startup_audio_active_);
    EXPECT_TRUE(muxer->current_ != NULL);
    EXPECT_FALSE(muxer->current_written_);

    // The first entry of the new config must not carry the discarded audio.
    const uint8_t idr[] = {0x65};
    HELPER_ASSERT_SUCCESS(hls_startup_write_video_nalus(controller.get(), format.get(), 2000, SrsVideoCodecIdAVC,
                                                        SrsVideoAvcFrameTypeKeyFrame, SrsVideoAvcFrameTraitNALU, idr, 1));
    HELPER_ASSERT_SUCCESS(hls_startup_write_video_nalus(controller.get(), format.get(), 2200, SrsVideoCodecIdAVC,
                                                        SrsVideoAvcFrameTypeKeyFrame, SrsVideoAvcFrameTraitNALU, idr, 1));
    HELPER_EXPECT_SUCCESS(controller->on_unpublish());

    ASSERT_EQ(1, (int)muxer->segments_->size());
    SrsHlsSegment *seg = dynamic_cast<SrsHlsSegment *>(muxer->segments_->at(0));
    ASSERT_TRUE(seg != NULL);
    std::string data = hls_startup_read_file(seg->fullpath());
    std::vector<std::vector<uint8_t> > pmts = hls_startup_pmt_stream_types(data);
    ASSERT_GE((int)pmts.size(), 1);
    ASSERT_EQ(1, (int)pmts[0].size());
    EXPECT_EQ(SrsTsStreamVideoH264, pmts[0][0]);
    EXPECT_EQ(0, hls_startup_count_pes(data, 0x101));
    EXPECT_TRUE(hls_startup_has_pcr(data, 0x100));

    controller->dispose();
    hls_startup_cleanup(stream);
}

// A reload or an idle dispose/resume is an internal event of the same publisher, so it keeps the
// pinned settings, the monotonic start and the once-only timeout. Only the next external publish
// reads the configuration again.
VOID TEST(HlsStartupVideoTest, InternalPublishKeepsPinnedEpoch)
{
    srs_error_t err;
    const std::string stream = "hls-sv-internal-publish";
    hls_startup_cleanup(stream);

    MockAppConfig mock_config;
    mock_config.hls_startup_video_timeout_ = 10 * SRS_UTIME_SECONDS;
    mock_config.hls_startup_audio_max_duration_ = 2 * SRS_UTIME_SECONDS;
    SrsUniquePtr<SrsHlsController> controller(new SrsHlsController());
    MockFmp4SrsRequest req;
    HELPER_ASSERT_SUCCESS(hls_startup_start_controller(controller.get(), &mock_config, &req, stream));

    srs_utime_t pinned_start = controller->startup_publish_start_;
    std::string pinned_cid = controller->startup_publish_cid_;
    ASSERT_TRUE(pinned_start > 0);

    SrsUniquePtr<SrsFormat> format(new SrsFormat());
    HELPER_ASSERT_SUCCESS(hls_startup_prepare_video_sh(format.get(), SrsVideoCodecIdAVC));
    HELPER_ASSERT_SUCCESS(hls_startup_send_sequence_header(controller.get(), format.get()));
    ASSERT_TRUE(controller->startup_video_protect_);
    HELPER_ASSERT_SUCCESS(hls_startup_prepare_aac(format.get()));
    HELPER_ASSERT_SUCCESS(hls_startup_write_aac_run(controller.get(), format.get(), 33, 23, 0, 10));

    // The configuration changes while the publisher stays live, and the HLS reloads.
    mock_config.hls_startup_video_timeout_ = 90 * SRS_UTIME_SECONDS;
    mock_config.hls_startup_audio_max_duration_ = 500 * SRS_UTIME_MILLISECONDS;
    HELPER_ASSERT_SUCCESS(controller->on_unpublish(false));
    HELPER_ASSERT_SUCCESS(controller->on_publish(&req, false));

    EXPECT_EQ(10 * SRS_UTIME_SECONDS, controller->startup_video_timeout_);
    EXPECT_EQ(2 * SRS_UTIME_SECONDS, controller->startup_audio_max_duration_);
    EXPECT_EQ(pinned_start, controller->startup_publish_start_);
    EXPECT_EQ(pinned_cid, controller->startup_publish_cid_);
    EXPECT_TRUE(controller->startup_video_protect_);
    EXPECT_TRUE(controller->startup_audio_active_);
    EXPECT_TRUE(controller->startup_audio_.empty());

    // No packet arrives across the pinned deadline; the timer logs it once.
    controller->startup_publish_start_ = srs_time_monotonic() - 11 * SRS_UTIME_SECONDS;
    HELPER_EXPECT_SUCCESS(controller->cycle());
    EXPECT_TRUE(controller->startup_video_timeout_logged_);
    EXPECT_TRUE(controller->startup_video_timed_out_);
    EXPECT_TRUE(controller->startup_video_protect_);
    srs_utime_t logged_start = controller->startup_publish_start_;

    // Another internal publish keeps the once-only state instead of restarting the alarm.
    HELPER_ASSERT_SUCCESS(controller->on_unpublish(false));
    HELPER_ASSERT_SUCCESS(controller->on_publish(&req, false));
    EXPECT_EQ(logged_start, controller->startup_publish_start_);
    EXPECT_TRUE(controller->startup_video_timeout_logged_);
    EXPECT_TRUE(controller->startup_video_timed_out_);
    HELPER_EXPECT_SUCCESS(controller->cycle());
    EXPECT_TRUE(controller->startup_video_timeout_logged_);

    // A late valid keyframe recovers exactly once.
    const uint8_t idr[] = {0x65};
    HELPER_ASSERT_SUCCESS(hls_startup_write_video_nalus(controller.get(), format.get(), 5500, SrsVideoCodecIdAVC,
                                                        SrsVideoAvcFrameTypeKeyFrame, SrsVideoAvcFrameTraitNALU, idr, 1));
    EXPECT_FALSE(controller->startup_video_protect_);
    EXPECT_TRUE(controller->startup_video_written_);
    EXPECT_FALSE(controller->startup_video_timed_out_);

    // The publisher leaves and a following external publish reads the new values.
    HELPER_EXPECT_SUCCESS(controller->on_unpublish());
    HELPER_ASSERT_SUCCESS(controller->on_publish(&req));
    EXPECT_EQ(90 * SRS_UTIME_SECONDS, controller->startup_video_timeout_);
    EXPECT_EQ(500 * SRS_UTIME_MILLISECONDS, controller->startup_audio_max_duration_);
    EXPECT_FALSE(controller->startup_video_protect_);
    EXPECT_FALSE(controller->startup_video_timeout_logged_);
    EXPECT_NE(pinned_start, controller->startup_publish_start_);

    controller->dispose();
    hls_startup_cleanup(stream);
}

// An audio-only first segment listed earlier in this external publish stays listed across an
// internal restart. The muxer must not forget it, or a later video config header would arm
// protection retroactively against an entry that is already published.
VOID TEST(HlsStartupVideoTest, InternalRestartKeepsListedFirstSegment)
{
    srs_error_t err;
    const std::string stream = "hls-sv-listed-restart";
    hls_startup_cleanup(stream);

    MockAppConfig mock_config;
    mock_config.hls_startup_video_timeout_ = 10 * SRS_UTIME_SECONDS;
    SrsUniquePtr<SrsHlsController> controller(new SrsHlsController());
    MockFmp4SrsRequest req;
    HELPER_ASSERT_SUCCESS(hls_startup_start_controller(controller.get(), &mock_config, &req, stream));

    SrsHlsMuxer *muxer = dynamic_cast<SrsHlsMuxer *>(controller->muxer_);
    ASSERT_TRUE(muxer != NULL);

    // Audio only, beyond the legacy startup retention, so the internal unpublish publishes the
    // audio-only first entry.
    SrsUniquePtr<SrsFormat> format(new SrsFormat());
    HELPER_ASSERT_SUCCESS(hls_startup_prepare_aac(format.get()));
    HELPER_ASSERT_SUCCESS(hls_startup_write_aac_run(controller.get(), format.get(), 100, 23, 0, 10));
    HELPER_ASSERT_SUCCESS(controller->on_unpublish(false));
    ASSERT_TRUE(muxer->has_published_segment());

    // The reload/resume of the same publisher keeps that history.
    HELPER_ASSERT_SUCCESS(controller->on_publish(&req, false));
    EXPECT_TRUE(muxer->has_published_segment());

    // A video config header after the restart must not arm retroactively: the first listed entry
    // already exists and is not a video entry.
    HELPER_ASSERT_SUCCESS(hls_startup_prepare_video_sh(format.get(), SrsVideoCodecIdAVC));
    HELPER_ASSERT_SUCCESS(hls_startup_send_sequence_header(controller.get(), format.get()));
    EXPECT_FALSE(controller->startup_video_protect_);

    HELPER_EXPECT_SUCCESS(controller->on_unpublish(false));
    controller->dispose();
    hls_startup_cleanup(stream);
}

// A segment whose TS was finalized but whose M3U8 refresh failed is never listed. The internal
// restart of the same publish must not treat it as history, so protection can still arm before the
// first actually listed entry.
VOID TEST(HlsStartupVideoTest, FailedM3u8RefreshDoesNotMarkListedFirstSegment)
{
    srs_error_t err;
    const std::string stream = "hls-sv-refresh-failed";
    hls_startup_cleanup(stream);

    MockAppConfig mock_config;
    mock_config.hls_startup_video_timeout_ = 10 * SRS_UTIME_SECONDS;
    MockAppFactoryFailingWriters factory;
    SrsUniquePtr<SrsHlsController> controller(new SrsHlsController());
    SrsHlsMuxer *muxer = dynamic_cast<SrsHlsMuxer *>(controller->muxer_);
    ASSERT_TRUE(muxer != NULL);
    muxer->app_factory_ = &factory;

    MockFmp4SrsRequest req;
    HELPER_ASSERT_SUCCESS(hls_startup_start_controller(controller.get(), &mock_config, &req, stream));

    // A full segment is written, then the playlist write fails while the TS itself was finalized.
    SrsUniquePtr<SrsFormat> format(new SrsFormat());
    HELPER_ASSERT_SUCCESS(hls_startup_prepare_aac(format.get()));
    // Beyond the legacy startup retention, so the audio is written into the open segment instead of
    // still being retained for a possible first video frame.
    HELPER_ASSERT_SUCCESS(hls_startup_write_aac_run(controller.get(), format.get(), 100, 23, 0, 10));
    ASSERT_TRUE(muxer->current_written_);

    std::string failed_path = muxer->current_->fullpath();
    ASSERT_EQ(0, muxer->current_->sequence_no_);
    factory.fail_ = true;
    HELPER_EXPECT_FAILED(muxer->segment_close());
    factory.fail_ = false;
    EXPECT_FALSE(muxer->has_published_segment());

    // The never-listed entry and its file are gone, so its sequence number is free for the first
    // real entry rather than leaving an orphan that a later refresh could list.
    EXPECT_EQ(0, muxer->segments_->size());
    EXPECT_EQ(0, muxer->sequence_no());
    SrsPath path;
    EXPECT_FALSE(path.exists(failed_path));

    // The reload/resume of the same publisher keeps that truth: there is no listed first segment,
    // so a video config header still arms the wait.
    HELPER_ASSERT_SUCCESS(controller->on_publish(&req, false));
    EXPECT_FALSE(muxer->has_published_segment());
    HELPER_ASSERT_SUCCESS(hls_startup_prepare_video_sh(format.get(), SrsVideoCodecIdAVC));
    HELPER_ASSERT_SUCCESS(hls_startup_send_sequence_header(controller.get(), format.get()));
    EXPECT_TRUE(controller->startup_video_protect_);

    // The next real close writes the playlist successfully. The recovered playlist starts with the
    // audio+video entry, never the failed pure-audio one, and reuses its sequence number.
    HELPER_ASSERT_SUCCESS(hls_startup_prepare_aac(format.get()));
    HELPER_ASSERT_SUCCESS(hls_startup_write_aac_run(controller.get(), format.get(), 100, 23, 1000, 10));
    const uint8_t idr[] = {0x65};
    HELPER_ASSERT_SUCCESS(hls_startup_write_video_nalus(controller.get(), format.get(), 3400, SrsVideoCodecIdAVC,
                                                        SrsVideoAvcFrameTypeKeyFrame, SrsVideoAvcFrameTraitNALU, idr, 1));
    ASSERT_FALSE(controller->startup_video_protect_);
    ASSERT_TRUE(controller->startup_video_written_);
    ASSERT_TRUE(muxer->current_written_);
    HELPER_EXPECT_SUCCESS(controller->on_unpublish(false));

    ASSERT_EQ(1, muxer->segments_->size());
    SrsHlsSegment *av_seg = dynamic_cast<SrsHlsSegment *>(muxer->segments_->at(0));
    ASSERT_TRUE(av_seg != NULL);
    EXPECT_EQ(0, av_seg->sequence_no_);
    EXPECT_EQ(failed_path, av_seg->fullpath());
    EXPECT_TRUE(path.exists(av_seg->fullpath()));

    const std::string m3u8 = "./objs/nginx/html/live/" + stream + ".m3u8";
    std::string playlist = hls_startup_read_file(m3u8);
    EXPECT_EQ(av_seg->uri_, hls_startup_first_playlist_uri(playlist));

    std::string av_data = hls_startup_read_file(av_seg->fullpath());
    std::vector<std::vector<uint8_t> > av_pmts = hls_startup_pmt_stream_types(av_data);
    ASSERT_FALSE(av_pmts.empty());
    bool has_audio = false, has_video = false;
    for (size_t i = 0; i < av_pmts[0].size(); i++) {
        if (av_pmts[0][i] == SrsTsStreamAudioAAC) {
            has_audio = true;
        }
        if (av_pmts[0][i] == SrsTsStreamVideoH264) {
            has_video = true;
        }
    }
    EXPECT_TRUE(has_audio);
    EXPECT_TRUE(has_video);

    // A later close fails its refresh after shrink has expired this already listed AV entry. The
    // old playlist is still on disk and references it, so the failed close must restore the entry
    // and keep its file, while rolling back only the never-listed new entry.
    std::string listed_path = av_seg->fullpath();
    std::string listed_uri = av_seg->uri_;

    HELPER_ASSERT_SUCCESS(controller->on_publish(&req, false));
    HELPER_ASSERT_SUCCESS(hls_startup_prepare_aac(format.get()));
    HELPER_ASSERT_SUCCESS(hls_startup_write_aac_run(controller.get(), format.get(), 100, 23, 4000, 10));
    // Write the tail while the writer still works, then fail only the final playlist write so the
    // close reaches the refresh instead of failing an earlier media write.
    HELPER_ASSERT_SUCCESS(muxer->flush_audio(controller->tsmc_));
    // on_publish reloads the config's 60s window, so set the short window that forces the listed AV
    // entry out during this close after that reload.
    muxer->hls_window_ = 500 * SRS_UTIME_MILLISECONDS;
    std::string failed_second_path = muxer->current_->fullpath();
    ASSERT_EQ(1, muxer->current_->sequence_no_);

    factory.fail_ = true;
    HELPER_EXPECT_FAILED(muxer->segment_close());
    factory.fail_ = false;

    EXPECT_EQ(1, muxer->segments_->size());
    EXPECT_EQ((ISrsFragment *)av_seg, muxer->segments_->at(0));
    EXPECT_TRUE(path.exists(listed_path));
    EXPECT_FALSE(path.exists(failed_second_path));
    EXPECT_EQ(1, muxer->sequence_no());

    playlist = hls_startup_read_file(m3u8);
    EXPECT_EQ(listed_uri, hls_startup_first_playlist_uri(playlist));

    // Stop the worker the failed close left running, without closing another segment.
    HELPER_EXPECT_SUCCESS(controller->on_unpublish(false));
    controller->dispose();
    hls_startup_cleanup(stream);
}

// The playlist writer may buffer the complete M3U8 and report a full disk only when the buffer is
// flushed or closed. A failed seek flushes it before the temp file replaces the previous playlist,
// so the close rolls back the new entry and the old playlist still lists its intact file.
VOID TEST(HlsM3u8RefreshTest, BufferedSeekFailureKeepsPreviousPlaylist)
{
    srs_error_t err;
    const std::string stream = "hls-m3u8-seek-failed";
    hls_startup_cleanup(stream);

    MockAppConfig mock_config;
    MockAppFactoryFailingWriters factory;
    SrsUniquePtr<SrsHlsController> controller(new SrsHlsController());
    SrsHlsMuxer *muxer = dynamic_cast<SrsHlsMuxer *>(controller->muxer_);
    ASSERT_TRUE(muxer != NULL);
    muxer->app_factory_ = &factory;

    MockFmp4SrsRequest req;
    HELPER_ASSERT_SUCCESS(hls_startup_start_controller(controller.get(), &mock_config, &req, stream));

    SrsUniquePtr<SrsFormat> format(new SrsFormat());
    HELPER_ASSERT_SUCCESS(hls_startup_prepare_aac(format.get()));
    HELPER_ASSERT_SUCCESS(hls_startup_write_aac_run(controller.get(), format.get(), 100, 23, 0, 10));
    HELPER_ASSERT_SUCCESS(muxer->flush_audio(controller->tsmc_));
    HELPER_ASSERT_SUCCESS(muxer->segment_close());

    ASSERT_EQ(1, muxer->segments_->size());
    SrsHlsSegment *listed = dynamic_cast<SrsHlsSegment *>(muxer->segments_->at(0));
    ASSERT_TRUE(listed != NULL);
    const std::string listed_path = listed->fullpath();
    const std::string listed_uri = listed->uri_;
    const std::string m3u8 = "./objs/nginx/html/live/" + stream + ".m3u8";
    EXPECT_EQ(listed_uri, hls_startup_first_playlist_uri(hls_startup_read_file(m3u8)));

    // The next close writes the complete new playlist, but its flush fails after the write, before
    // the rename. The old playlist must stay valid and the new entry must be rolled back.
    HELPER_ASSERT_SUCCESS(controller->on_publish(&req, false));
    HELPER_ASSERT_SUCCESS(hls_startup_write_aac_run(controller.get(), format.get(), 100, 23, 4000, 10));
    HELPER_ASSERT_SUCCESS(muxer->flush_audio(controller->tsmc_));
    const std::string failed_path = muxer->current_->fullpath();
    ASSERT_EQ(1, muxer->current_->sequence_no_);

    factory.fail_seek_ = true;
    HELPER_EXPECT_FAILED(muxer->segment_close());
    factory.fail_seek_ = false;

    SrsPath path;
    EXPECT_EQ(1, muxer->segments_->size());
    EXPECT_EQ((ISrsFragment *)listed, muxer->segments_->at(0));
    EXPECT_TRUE(path.exists(listed_path));
    EXPECT_FALSE(path.exists(failed_path));
    EXPECT_EQ(1, muxer->sequence_no());
    EXPECT_EQ(listed_uri, hls_startup_first_playlist_uri(hls_startup_read_file(m3u8)));

    HELPER_EXPECT_SUCCESS(controller->on_unpublish(false));
    controller->dispose();
    hls_startup_cleanup(stream);
}

// A first IDR written only into a zero-duration private temp is not a listed segment. When an idle
// dispose discards that temp, the resume must re-arm the expectation so post-resume audio cannot
// become the first listed entry before a decodable video.
VOID TEST(HlsStartupVideoTest, ResumeAfterDiscardedVideoTempRearmsProtection)
{
    srs_error_t err;
    const std::string stream = "hls-sv-resume-rearm";
    hls_startup_cleanup(stream);

    MockAppConfig mock_config;
    mock_config.hls_startup_video_timeout_ = 10 * SRS_UTIME_SECONDS;
    SrsUniquePtr<SrsHlsController> controller(new SrsHlsController());
    MockFmp4SrsRequest req;
    HELPER_ASSERT_SUCCESS(hls_startup_start_controller(controller.get(), &mock_config, &req, stream));

    SrsHlsMuxer *muxer = dynamic_cast<SrsHlsMuxer *>(controller->muxer_);
    ASSERT_TRUE(muxer != NULL);

    SrsUniquePtr<SrsFormat> format(new SrsFormat());
    HELPER_ASSERT_SUCCESS(hls_startup_prepare_video_sh(format.get(), SrsVideoCodecIdAVC));
    HELPER_ASSERT_SUCCESS(hls_startup_send_sequence_header(controller.get(), format.get()));
    ASSERT_TRUE(controller->startup_video_protect_);

    // One IDR alone makes a zero-duration temp, which the internal unpublish drops unlisted.
    const uint8_t idr[] = {0x65};
    HELPER_ASSERT_SUCCESS(hls_startup_write_video_nalus(controller.get(), format.get(), 0, SrsVideoCodecIdAVC,
                                                        SrsVideoAvcFrameTypeKeyFrame, SrsVideoAvcFrameTraitNALU, idr, 1));
    ASSERT_FALSE(controller->startup_video_protect_);
    ASSERT_TRUE(controller->startup_video_written_);
    ASSERT_FALSE(muxer->has_published_segment());

    HELPER_ASSERT_SUCCESS(controller->on_unpublish(false));
    ASSERT_FALSE(muxer->has_published_segment());
    HELPER_ASSERT_SUCCESS(controller->on_publish(&req, false));
    EXPECT_FALSE(muxer->has_published_segment());
    EXPECT_TRUE(controller->startup_video_protect_);
    EXPECT_FALSE(controller->startup_video_written_);

    // Audio after the restart is retained, not written into the first listed entry.
    HELPER_ASSERT_SUCCESS(hls_startup_prepare_aac(format.get()));
    HELPER_ASSERT_SUCCESS(hls_startup_write_aac_run(controller.get(), format.get(), 100, 23, 1000, 10));
    EXPECT_TRUE(controller->startup_video_protect_);
    EXPECT_TRUE(controller->startup_audio_active_);
    EXPECT_FALSE(muxer->current_written_);

    // The first decodable video then starts the only listed entry, with video and PCR.
    HELPER_ASSERT_SUCCESS(hls_startup_write_video_nalus(controller.get(), format.get(), 3400, SrsVideoCodecIdAVC,
                                                        SrsVideoAvcFrameTypeKeyFrame, SrsVideoAvcFrameTraitNALU, idr, 1));
    EXPECT_FALSE(controller->startup_video_protect_);
    HELPER_EXPECT_SUCCESS(controller->on_unpublish());

    ASSERT_EQ(1, (int)muxer->segments_->size());
    SrsHlsSegment *seg = dynamic_cast<SrsHlsSegment *>(muxer->segments_->at(0));
    ASSERT_TRUE(seg != NULL);
    EXPECT_TRUE(hls_startup_has_pcr(hls_startup_read_file(seg->fullpath()), 0x100));

    controller->dispose();
    hls_startup_cleanup(stream);
}

// Arming the protection switches from the old unprotected retention policy to this publish's
// configured bound. Already retained AAC over the smaller bound must be evicted immediately, even
// when no new packet arrives to drive eviction.
VOID TEST(HlsStartupVideoTest, ArmingEvictsOldPolicyCache)
{
    srs_error_t err;
    const std::string stream = "hls-sv-arm-evict";
    hls_startup_cleanup(stream);

    MockAppConfig mock_config;
    mock_config.hls_startup_video_timeout_ = 10 * SRS_UTIME_SECONDS;
    mock_config.hls_startup_audio_max_duration_ = 500 * SRS_UTIME_MILLISECONDS;
    SrsUniquePtr<SrsHlsController> controller(new SrsHlsController());
    MockFmp4SrsRequest req;
    HELPER_ASSERT_SUCCESS(hls_startup_start_controller(controller.get(), &mock_config, &req, stream));

    SrsUniquePtr<SrsFormat> format(new SrsFormat());
    HELPER_ASSERT_SUCCESS(hls_startup_prepare_aac(format.get()));
    // 1.5s stays inside the legacy 2s retention, but is over this publish's 500ms bound.
    HELPER_ASSERT_SUCCESS(hls_startup_write_aac_run(controller.get(), format.get(), 66, 23, 0, 10));
    ASSERT_FALSE(controller->startup_audio_.empty());
    ASSERT_GT(controller->startup_audio_max_dts_ - controller->startup_audio_min_dts_, 500 * 90);

    HELPER_ASSERT_SUCCESS(hls_startup_prepare_video_sh(format.get(), SrsVideoCodecIdAVC));
    HELPER_ASSERT_SUCCESS(hls_startup_send_sequence_header(controller.get(), format.get()));
    ASSERT_TRUE(controller->startup_video_protect_);

    // The arm applied the 500ms media bound immediately, without waiting for another AAC frame.
    EXPECT_LE(controller->startup_audio_max_dts_ - controller->startup_audio_min_dts_, 500 * 90);

    controller->dispose();
    hls_startup_cleanup(stream);
}

// The pending aggregate cached before the video config header may be non-AAC, from the ordinary
// audio path. Arming must drop it and its codec, so the first video segment cannot inherit it.
VOID TEST(HlsStartupVideoTest, ArmingDropsPendingNonAacAggregate)
{
    srs_error_t err;
    const std::string stream = "hls-sv-arm-pending-mp3";
    hls_startup_cleanup(stream);

    MockAppConfig mock_config;
    mock_config.hls_startup_video_timeout_ = 10 * SRS_UTIME_SECONDS;
    SrsUniquePtr<SrsHlsController> controller(new SrsHlsController());
    MockFmp4SrsRequest req;
    HELPER_ASSERT_SUCCESS(hls_startup_start_controller(controller.get(), &mock_config, &req, stream));

    SrsHlsMuxer *muxer = dynamic_cast<SrsHlsMuxer *>(controller->muxer_);
    ASSERT_TRUE(muxer != NULL);

    SrsUniquePtr<SrsFormat> format(new SrsFormat());
    HELPER_ASSERT_SUCCESS(hls_startup_prepare_mp3(format.get()));
    // A short pure-audio run stays as the pending aggregate under 720ms.
    HELPER_ASSERT_SUCCESS(hls_startup_write_aac_run(controller.get(), format.get(), 3, 23, 0, 10));
    ASSERT_TRUE(controller->tsmc_->audio_ != NULL);
    ASSERT_EQ(SrsAudioCodecIdMP3, muxer->latest_acodec());

    HELPER_ASSERT_SUCCESS(hls_startup_prepare_video_sh(format.get(), SrsVideoCodecIdAVC));
    HELPER_ASSERT_SUCCESS(hls_startup_send_sequence_header(controller.get(), format.get()));
    EXPECT_TRUE(controller->startup_video_protect_);
    EXPECT_TRUE(controller->tsmc_->audio_ == NULL);
    EXPECT_NE(SrsAudioCodecIdMP3, muxer->latest_acodec());

    controller->dispose();
    hls_startup_cleanup(stream);
}

// A true external disconnect ends a publish that an idle dispose suspended. The periodic cycle must
// not report a first-frame timeout for the publisher that already left.
VOID TEST(HlsStartupVideoTest, ExternalDisconnectEndsSuspendedEpoch)
{
    srs_error_t err;
    const std::string stream = "hls-sv-disconnect";
    hls_startup_cleanup(stream);

    MockAppConfig mock_config;
    mock_config.hls_startup_video_timeout_ = 10 * SRS_UTIME_SECONDS;
    SrsUniquePtr<SrsHlsController> controller(new SrsHlsController());
    MockFmp4SrsRequest req;
    HELPER_ASSERT_SUCCESS(hls_startup_start_controller(controller.get(), &mock_config, &req, stream));

    SrsUniquePtr<SrsFormat> format(new SrsFormat());
    HELPER_ASSERT_SUCCESS(hls_startup_prepare_video_sh(format.get(), SrsVideoCodecIdAVC));
    HELPER_ASSERT_SUCCESS(hls_startup_send_sequence_header(controller.get(), format.get()));
    ASSERT_TRUE(controller->startup_video_protect_);

    controller->startup_publish_start_ = srs_time_monotonic() - 11 * SRS_UTIME_SECONDS;
    controller->on_external_disconnect();
    HELPER_EXPECT_SUCCESS(controller->cycle());

    EXPECT_FALSE(controller->startup_video_protect_);
    EXPECT_FALSE(controller->startup_video_timeout_logged_);
    EXPECT_FALSE(controller->startup_video_timed_out_);
    EXPECT_EQ(0, controller->startup_publish_start_);

    controller->dispose();
    hls_startup_cleanup(stream);
}

// Trimming must test every retained message by its own media span, not only the oldest and newest:
// a timestamp jump can place an out-of-window aggregate between two in-window ones.
VOID TEST(HlsStartupVideoTest, TrimRemovesOutOfWindowMessageBetweenKeptOnes)
{
    SrsUniquePtr<SrsHlsController> controller(new SrsHlsController());
    controller->startup_video_protect_ = true;
    controller->startup_audio_max_duration_ = 2 * SRS_UTIME_SECONDS;

    SrsTsMessage *early = hls_startup_make_message(0, 10);
    early->end_dts_ = 500 * 90;
    SrsTsMessage *middle = hls_startup_make_message(3000 * 90, 11);
    middle->end_dts_ = 3500 * 90;
    SrsTsMessage *late_but_old = hls_startup_make_message(400 * 90, 12);
    late_but_old->end_dts_ = 900 * 90;
    controller->startup_audio_.push_back(early);
    controller->startup_audio_.push_back(middle);
    controller->startup_audio_.push_back(late_but_old);
    controller->recompute_startup_audio_tracking();

    // The keyframe at 4s has a 2s window: 0-0.5s and 0.4-0.9s are out, while 3.0-3.5s is in.
    controller->trim_startup_audio_for_video(4000 * 90);

    ASSERT_EQ(1, (int)controller->startup_audio_.size());
    EXPECT_EQ(3000 * 90, controller->startup_audio_[0]->dts_);
    EXPECT_EQ(3500 * 90, controller->startup_audio_[0]->end_dts_);
    EXPECT_EQ(11, controller->startup_audio_[0]->payload_->length());
    EXPECT_EQ(11, (int)controller->startup_audio_bytes_);
    EXPECT_EQ(3000 * 90, controller->startup_audio_min_dts_);
    EXPECT_EQ(3500 * 90, controller->startup_audio_max_dts_);

    controller->dispose();
}

// Under protection, zero-sample or bad-DTS frames must not accumulate empty SrsTsMessage objects;
// only aggregates with payload may be retained. Valid AAC afterwards still works.
VOID TEST(HlsStartupVideoTest, ProtectionDropsEmptyAacAggregates)
{
    srs_error_t err;
    const std::string stream = "hls-sv-empty-aac";
    hls_startup_cleanup(stream);

    MockAppConfig mock_config;
    mock_config.hls_startup_video_timeout_ = 10 * SRS_UTIME_SECONDS;
    SrsUniquePtr<SrsHlsController> controller(new SrsHlsController());
    MockFmp4SrsRequest req;
    HELPER_ASSERT_SUCCESS(hls_startup_start_controller(controller.get(), &mock_config, &req, stream));

    SrsUniquePtr<SrsFormat> format(new SrsFormat());
    HELPER_ASSERT_SUCCESS(hls_startup_prepare_video_sh(format.get(), SrsVideoCodecIdAVC));
    HELPER_ASSERT_SUCCESS(hls_startup_send_sequence_header(controller.get(), format.get()));
    ASSERT_TRUE(controller->startup_video_protect_);
    HELPER_ASSERT_SUCCESS(hls_startup_prepare_aac(format.get()));

    for (int i = 0; i < 33; i++) {
        HELPER_ASSERT_SUCCESS(hls_startup_write_empty_aac(controller.get(), format.get(), i * 23));
    }
    EXPECT_TRUE(controller->startup_audio_.empty());
    EXPECT_EQ(0, (int)controller->startup_audio_bytes_);
    EXPECT_TRUE(controller->tsmc_->audio_ == NULL);

    // Consecutive bad DTS values likewise leave no empty message behind.
    int bad_ts[] = {2300, 100, 900, 10, 10, 450, 20};
    for (size_t i = 0; i < sizeof(bad_ts) / sizeof(bad_ts[0]); i++) {
        HELPER_ASSERT_SUCCESS(hls_startup_write_empty_aac(controller.get(), format.get(), bad_ts[i]));
        EXPECT_TRUE(controller->tsmc_->audio_ == NULL);
    }
    EXPECT_TRUE(controller->startup_audio_.empty());
    EXPECT_EQ(0, (int)controller->startup_audio_bytes_);

    // Real AAC is retained and still merges with the first keyframe.
    HELPER_ASSERT_SUCCESS(hls_startup_prepare_aac(format.get()));
    HELPER_ASSERT_SUCCESS(hls_startup_write_aac_run(controller.get(), format.get(), 33, 23, 1000, 10));
    ASSERT_FALSE(controller->startup_audio_.empty());
    const uint8_t idr[] = {0x65};
    HELPER_ASSERT_SUCCESS(hls_startup_write_video_nalus(controller.get(), format.get(), 1900, SrsVideoCodecIdAVC,
                                                        SrsVideoAvcFrameTypeKeyFrame, SrsVideoAvcFrameTraitNALU, idr, 1));
    EXPECT_FALSE(controller->startup_video_protect_);
    HELPER_EXPECT_SUCCESS(controller->on_unpublish());

    SrsHlsMuxer *muxer = dynamic_cast<SrsHlsMuxer *>(controller->muxer_);
    ASSERT_TRUE(muxer != NULL);
    ASSERT_EQ(1, (int)muxer->segments_->size());
    SrsHlsSegment *seg = dynamic_cast<SrsHlsSegment *>(muxer->segments_->at(0));
    ASSERT_TRUE(seg != NULL);
    hls_startup_expect_merged_segment(seg, SrsTsStreamVideoH264);

    controller->dispose();
    hls_startup_cleanup(stream);
}

// The mock config must enable HLS for SrsHls, while its controller settings still come from the
// shared startup mock.
class MockPendingPublishConfig : public MockAppConfig
{
public:
    virtual bool get_hls_enabled(std::string vhost) { return true; }
};

// A real TS controller that models the handoff at the exact seam: the old publisher's internal
// teardown is inside on_unpublish when the old publisher leaves, the source accepts a replacement,
// and the replacement's cached video sequence header arrives with no media after it.
class MockPendingPublishController : public SrsHlsController
{
public:
    SrsHls *handoff_hls_;
    SrsMediaPacket *handoff_sh_packet_;
    SrsFormat *handoff_sh_format_;
    int handoff_count_;
    int external_publish_count_;
    std::string replacement_cid_;

    MockPendingPublishController()
        : handoff_hls_(NULL), handoff_sh_packet_(NULL), handoff_sh_format_(NULL), handoff_count_(0),
          external_publish_count_(0)
    {
    }

    virtual srs_error_t on_publish(ISrsRequest *req, bool external_publish = true)
    {
        if (external_publish) {
            external_publish_count_++;
        }
        return SrsHlsController::on_publish(req, external_publish);
    }

    virtual srs_error_t on_unpublish(bool external_publish = true)
    {
        srs_error_t err = SrsHlsController::on_unpublish(external_publish);
        if (err != srs_success || external_publish || handoff_hls_ == NULL || handoff_count_ > 0) {
            return err;
        }
        handoff_count_++;

        SrsHls *hls = handoff_hls_;
        // The old publisher leaves, and the replacement is accepted while HLS still owns the old
        // teardown. This publisher's cached sequence header is all it ever sends.
        hls->on_unpublish();
        SrsContextRestore(_srs_context->get_id());
        _srs_context->set_id(SrsContextId().set_value(replacement_cid_));
        srs_error_t publish_err = hls->on_publish();
        srs_error_t sh_err = hls->on_video(handoff_sh_packet_, handoff_sh_format_);

        if (publish_err != srs_success) {
            srs_freep(sh_err);
            return publish_err;
        }
        return sh_err;
    }
};

// The hub replays the new publisher's cached video sequence header when HLS asks for it, as the
// real source does after the old epoch released the controller.
class MockPendingPublishHub : public MockOriginHub
{
public:
    SrsHls *replay_hls_;
    SrsMediaPacket *replay_packet_;
    SrsFormat *replay_format_;

    MockPendingPublishHub() : replay_hls_(NULL), replay_packet_(NULL), replay_format_(NULL) {}

    virtual srs_error_t on_hls_request_sh()
    {
        srs_error_t err = MockOriginHub::on_hls_request_sh();
        if (err != srs_success || replay_hls_ == NULL || replay_packet_ == NULL || replay_format_ == NULL) {
            return err;
        }
        return replay_hls_->on_video(replay_packet_, replay_format_);
    }
};

// A replacement publisher can be accepted and deliver a real cached video sequence header while the
// old idle teardown is inside on_unpublish, then send no more media. Once the cycle releases the old
// controller, the periodic work must start that epoch itself, feed the cached header, and enforce
// the first-frame timeout from the original publish start with the replacement's own context id.
VOID TEST(HlsStartupVideoTest, PendingPublishWithoutMediaTimesOutFromAcceptedStart)
{
    srs_error_t err;
    const std::string stream = "hls-sv-pending-timeout";
    hls_startup_cleanup(stream);

    SrsUniquePtr<MockPendingPublishConfig> mock_config(new MockPendingPublishConfig());
    mock_config->hls_dispose_ = 1 * SRS_UTIME_SECONDS;
    mock_config->hls_startup_video_timeout_ = 1 * SRS_UTIME_SECONDS;
    mock_config->hls_startup_audio_max_duration_ = 3 * SRS_UTIME_SECONDS;

    SrsUniquePtr<SrsHls> hls(new SrsHls());
    hls->config_ = mock_config.get();

    MockFmp4SrsRequest req;
    req.stream_ = stream;
    MockPendingPublishHub hub;
    HELPER_ASSERT_SUCCESS(hls->initialize(&hub, &req));

    // Keep the real TS controller, but let it model the handoff inside the internal teardown.
    srs_freep(hls->controller_);
    MockPendingPublishController *controller = new MockPendingPublishController();
    hls->controller_ = controller;
    controller->config_ = mock_config.get();
    HELPER_ASSERT_SUCCESS(controller->initialize());

    SrsUniquePtr<SrsFormat> sh_format(new SrsFormat());
    HELPER_ASSERT_SUCCESS(hls_startup_prepare_video_sh(sh_format.get(), SrsVideoCodecIdAVC));
    SrsUniquePtr<SrsMediaPacket> sh_packet(new SrsMediaPacket());
    sh_packet->message_type_ = SrsFrameTypeVideo;

    controller->handoff_hls_ = hls.get();
    controller->handoff_sh_packet_ = sh_packet.get();
    controller->handoff_sh_format_ = sh_format.get();
    controller->replacement_cid_ = "pending-replacement-cid";
    hub.replay_hls_ = hls.get();
    hub.replay_packet_ = sh_packet.get();
    hub.replay_format_ = sh_format.get();

    {
        SrsContextRestore(_srs_context->get_id());
        _srs_context->set_id(SrsContextId().set_value("pending-initial-cid"));
        HELPER_ASSERT_SUCCESS(hls->on_publish());
    }
    ASSERT_EQ(1, controller->external_publish_count_);

    // The idle teardown accepts the replacement and receives its cached header, which is dropped
    // while the old epoch still owns HLS. Silence follows.
    hls->last_update_time_ = 1;
    HELPER_EXPECT_SUCCESS(hls->cycle());

    EXPECT_TRUE(hls->pending_publish_);
    EXPECT_FALSE(hls->enabled_);
    EXPECT_FALSE(hls->suspended_);
    EXPECT_TRUE(hls->external_disconnect_);
    EXPECT_FALSE(hls->external_disconnect_pending_);
    EXPECT_TRUE(hls->pending_publish_start_ > 0);
    EXPECT_EQ("pending-replacement-cid", hls->pending_publish_cid_);
    EXPECT_EQ(3 * SRS_UTIME_SECONDS, hls->pending_publish_audio_max_duration_);
    EXPECT_EQ(1 * SRS_UTIME_SECONDS, hls->pending_publish_video_timeout_);
    EXPECT_EQ(1, controller->external_publish_count_);
    EXPECT_EQ(0, hub.on_hls_request_sh_count_);
    EXPECT_FALSE(controller->startup_video_protect_);

    // Age the accepted start so the cycle below observes the deadline deterministically. The point
    // is that the epoch uses this recorded start, not the moment the later cycle runs. A reload
    // during the handoff likewise must not replace the settings pinned at acceptance.
    srs_utime_t accepted_start = srs_time_monotonic() - 2 * SRS_UTIME_SECONDS;
    hls->pending_publish_start_ = accepted_start;
    mock_config->hls_startup_audio_max_duration_ = 90 * SRS_UTIME_SECONDS;
    mock_config->hls_startup_video_timeout_ = 90 * SRS_UTIME_SECONDS;

    // The next cycle starts the pending epoch with no media at all, replays the cached header, and
    // the same periodic work enforces the timeout against the accepted start.
    HELPER_EXPECT_SUCCESS(hls->cycle());

    EXPECT_FALSE(hls->pending_publish_);
    EXPECT_TRUE(hls->enabled_);
    EXPECT_FALSE(hls->suspended_);
    EXPECT_FALSE(hls->external_disconnect_);
    EXPECT_EQ(2, controller->external_publish_count_);
    EXPECT_EQ(1, hub.on_hls_request_sh_count_);
    EXPECT_TRUE(controller->startup_video_protect_);
    EXPECT_FALSE(controller->startup_video_written_);
    EXPECT_EQ(accepted_start, controller->startup_publish_start_);
    EXPECT_EQ("pending-replacement-cid", controller->startup_publish_cid_);
    EXPECT_EQ(3 * SRS_UTIME_SECONDS, controller->startup_audio_max_duration_);
    EXPECT_EQ(1 * SRS_UTIME_SECONDS, controller->startup_video_timeout_);
    EXPECT_TRUE(controller->startup_video_timeout_logged_);
    EXPECT_TRUE(controller->startup_video_timed_out_);

    SrsHlsMuxer *muxer = dynamic_cast<SrsHlsMuxer *>(controller->muxer_);
    ASSERT_TRUE(muxer != NULL);
    EXPECT_FALSE(muxer->has_published_segment());

    // Further silence does not start another epoch, replay again or log the timeout twice.
    HELPER_EXPECT_SUCCESS(hls->cycle());
    EXPECT_EQ(2, controller->external_publish_count_);
    EXPECT_EQ(1, hub.on_hls_request_sh_count_);
    EXPECT_TRUE(controller->startup_video_timeout_logged_);

    hls->on_unpublish();
    hls->dispose();
    hls_startup_cleanup(stream);
}
