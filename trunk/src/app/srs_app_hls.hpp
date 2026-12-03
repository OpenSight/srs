//
// Copyright (c) 2013-2025 The SRS Authors
//
// SPDX-License-Identifier: MIT
//

#ifndef SRS_APP_HLS_HPP
#define SRS_APP_HLS_HPP

#include <srs_core.hpp>

#include <sstream>
#include <string>
#include <vector>

#include <srs_app_async_call.hpp>
#include <srs_app_fragment.hpp>
#include <srs_kernel_codec.hpp>
#include <srs_kernel_file.hpp>
#include <srs_kernel_mp4.hpp>

class SrsFormat;
class SrsMediaPacket;
class SrsParsedVideoPacket;
class SrsAmf0Object;
class SrsRtmpJitter;
class SrsTsContextWriter;
class ISrsRequest;
class SrsPithyPrint;
class SrsLiveSource;
class SrsOriginHub;
class ISrsOriginHub;
class ISrsFileWriter;
class ISrsAppConfig;
class ISrsHttpHooks;
class SrsSimpleStream;
class SrsTsAacJitter;
class SrsTsMessage;
class SrsTsMessageCache;
class SrsHlsSegment;
class SrsTsContext;
class SrsFmp4SegmentEncoder;
class ISrsHttpHooks;
class ISrsAppConfig;
class ISrsAppFactory;

// The wrapper of m3u8 segment from specification:
//
// 3.3.2.  EXTINF
// The EXTINF tag specifies the duration of a media segment.
// TODO: refactor this to support fmp4 segment.
class SrsHlsSegment : public SrsFragment
{
public:
    // sequence number in m3u8.
    int sequence_no_;
    // ts uri in m3u8.
    std::string uri_;
    // The underlayer file writer.
    ISrsFileWriter *writer_;
    // The TS context writer to write TS to file.
    SrsTsContextWriter *tscw_;
    // Will be saved in m3u8 file.
    unsigned char iv_[16];
    // Whether the segment is encrypted with iv_, so the m3u8 writes its key. A segment of a publish without keys is
    // not, even when a reload turns keys on while it is still in the window.
    bool encrypted_;
    // Whether this segment starts a new track set, so the m3u8 writes a discontinuity before it even when no sequence
    // header arrived in it. Set at the first video media frame of a publish when the previous entry was audio-only.
    bool discontinuity_;
    // Whether this is the first video-bearing segment after an audio-only entry. The pending startup AAC written into
    // it may end after the first video DTS, so its measured span can be larger than the video timestamp suggests, and
    // it is kept when that span is positive even below the normal minimum duration.
    bool startup_video_;
    // The full key path.
    std::string keypath_;

public:
    SrsHlsSegment(SrsTsContext *c, SrsAudioCodecId ac, SrsVideoCodecId vc, ISrsFileWriter *w);
    virtual ~SrsHlsSegment();

public:
    void config_cipher(unsigned char *key, unsigned char *iv);
    // replace the placeholder
    virtual srs_error_t rename();
};

class SrsInitMp4Segment : public SrsFragment
{
// clang-format off
SRS_DECLARE_PRIVATE: // clang-format on
    ISrsFileWriter *fw_;
    SrsMp4M2tsInitEncoder init_;

// clang-format off
SRS_DECLARE_PRIVATE: // clang-format on
    // Key ID for encryption
    unsigned char kid_[16];
    // Constant IV for encryption
    unsigned char const_iv_[16];
    // IV size (8 or 16 bytes)
    uint8_t const_iv_size_;

public:
    SrsInitMp4Segment(ISrsFileWriter *fw);
    virtual ~SrsInitMp4Segment();

public:
    virtual srs_error_t config_cipher(unsigned char *kid, unsigned char *const_iv, uint8_t const_iv_size);
    // Write the init mp4 file, with the v_tid(video track id) and a_tid (audio track id).
    virtual srs_error_t write(SrsFormat *format, int v_tid, int a_tid);
    virtual srs_error_t write_video_only(SrsFormat *format, int v_tid);
    virtual srs_error_t write_audio_only(SrsFormat *format, int a_tid);

// clang-format off
SRS_DECLARE_PRIVATE: // clang-format on
    virtual srs_error_t init_encoder();
};

// TODO: merge this code with SrsFragmentedMp4 in dash
class SrsHlsM4sSegment : public SrsFragment
{
// clang-format off
SRS_DECLARE_PRIVATE: // clang-format on
    ISrsFileWriter *fw_;
    SrsFmp4SegmentEncoder enc_;

public:
    // m4s uri in m3u8.
    std::string uri_;
    // sequence number in m3u8.
    int sequence_no_;
    // IV for encryption, saved in m3u8 file.
    unsigned char iv_[16];
    // Whether the segment is encrypted with iv_, so the m3u8 writes its key. A segment of a publish without keys is
    // not, even when a reload turns keys on while it is still in the window.
    bool encrypted_;

public:
    SrsHlsM4sSegment(ISrsFileWriter *fw);
    virtual ~SrsHlsM4sSegment();

public:
    virtual srs_error_t initialize(int64_t time, uint32_t v_tid, uint32_t a_tid, int sequence_number, std::string m4s_path);
    virtual void config_cipher(unsigned char *key, unsigned char *iv);
    // Configure how cbcs finds the video slices to encrypt, see SrsFmp4SegmentEncoder.
    virtual void config_video_cipher(SrsVideoCodecId codec, int nalu_length_size);
    virtual srs_error_t write(SrsMediaPacket *shared_msg, SrsFormat *format);
    // Finalizes segment
    virtual srs_error_t reap(uint64_t dts);
};

// The hls async call: on_hls
class SrsDvrAsyncCallOnHls : public ISrsAsyncCallTask
{
// clang-format off
SRS_DECLARE_PRIVATE: // clang-format on
    ISrsAppConfig *config_;
    ISrsHttpHooks *hooks_;

// clang-format off
SRS_DECLARE_PRIVATE: // clang-format on
    SrsContextId cid_;
    std::string path_;
    std::string ts_url_;
    std::string m3u8_;
    std::string m3u8_url_;
    int seq_no_;
    ISrsRequest *req_;
    srs_utime_t duration_;

public:
    // TODO: FIXME: Use TBN 1000.
    SrsDvrAsyncCallOnHls(SrsContextId c, ISrsRequest *r, std::string p, std::string t, std::string m, std::string mu, int s, srs_utime_t d);
    virtual ~SrsDvrAsyncCallOnHls();

public:
    virtual srs_error_t call();
    virtual std::string to_string();
};

// The hls async call: on_hls_notify
class SrsDvrAsyncCallOnHlsNotify : public ISrsAsyncCallTask
{
// clang-format off
SRS_DECLARE_PRIVATE: // clang-format on
    ISrsAppConfig *config_;
    ISrsHttpHooks *hooks_;

// clang-format off
SRS_DECLARE_PRIVATE: // clang-format on
    SrsContextId cid_;
    std::string ts_url_;
    ISrsRequest *req_;

public:
    SrsDvrAsyncCallOnHlsNotify(SrsContextId c, ISrsRequest *r, std::string u);
    virtual ~SrsDvrAsyncCallOnHlsNotify();

public:
    virtual srs_error_t call();
    virtual std::string to_string();
};

// The HLS muxer interface.
class ISrsHlsMuxer
{
public:
    ISrsHlsMuxer();
    virtual ~ISrsHlsMuxer();

public:
    virtual srs_error_t initialize() = 0;
    virtual void dispose() = 0;

public:
    virtual int sequence_no() = 0;
    virtual std::string ts_url() = 0;
    virtual srs_utime_t duration() = 0;
    virtual int deviation() = 0;

public:
    virtual SrsAudioCodecId latest_acodec() = 0;
    virtual void set_latest_acodec(SrsAudioCodecId v) = 0;
    virtual SrsVideoCodecId latest_vcodec() = 0;
    virtual void set_latest_vcodec(SrsVideoCodecId v) = 0;

public:
    virtual bool pure_audio() = 0;
    virtual bool is_segment_overflow() = 0;
    virtual bool is_segment_absolutely_overflow() = 0;
    virtual bool wait_keyframe() = 0;
    // Whether a segment of this publish is already listed in the playlist. Recovered entries from a
    // previous publish do not count.
    virtual bool has_published_segment() = 0;
    // Whether video media was actually written into a segment of this publish. A flush that reports
    // success without an open segment does not count.
    virtual bool has_written_video() = 0;
    // Whether a segment is currently open for writing.
    virtual bool is_segment_open() = 0;
    // Discard the current unlisted segment when it already holds audio written before any video, so
    // it can never be listed as a pure-audio entry, and open a fresh one. Returns whether discarded.
    virtual bool discard_unlisted_audio() = 0;

public:
    virtual srs_error_t on_publish(ISrsRequest *req, bool external_publish = true) = 0;
    virtual srs_error_t on_unpublish() = 0;
    virtual srs_error_t update_config(ISrsRequest *r, std::string entry_prefix,
                                      std::string path, std::string m3u8_file, std::string ts_file,
                                      srs_utime_t fragment, srs_utime_t window, bool ts_floor, double aof_ratio,
                                      bool cleanup, bool wait_keyframe, bool keys, int fragments_per_key,
                                      std::string key_file, std::string key_file_path, std::string key_url) = 0;
    virtual srs_error_t segment_open() = 0;
    virtual srs_error_t on_sequence_header() = 0;
    // Apply the video codec at the first video media frame. If the current segment already holds audio media, it is
    // finalized as its own audio-only entry and a new segment starts with the codec and a track-change discontinuity,
    // so the first video-bearing segment's first PMT advertises the real codec.
    virtual srs_error_t update_video_codec(SrsVideoCodecId vcodec) = 0;
    // Mark the current segment as the first video-bearing one, so the measured AAC span protects its duration.
    virtual void mark_startup_video() = 0;
    virtual srs_error_t flush_audio(SrsTsMessageCache *cache) = 0;
    virtual srs_error_t flush_video(SrsTsMessageCache *cache) = 0;
    virtual void update_duration(uint64_t dts) = 0;
    virtual srs_error_t segment_close() = 0;
    // Discard the in-progress segment after a write may have partially failed: close its writer,
    // unlink its temporary file, and free it without publishing or touching published segments.
    // Returns whether a segment was open.
    virtual bool discard_segment() = 0;
    virtual srs_error_t recover_hls() = 0;
};

// Mux the HLS stream(m3u8 and ts files).
// Generally, the m3u8 muxer only provides methods to open/close segments,
// to flush video/audio, without any mechenisms.
//
// That is, user must use HlsCache, which will control the methods of muxer,
// and provides HLS mechenisms.
// TODO: Rename to SrsHlsTsMuxer, for TS file only.
class SrsHlsMuxer : public ISrsHlsMuxer
{
// clang-format off
SRS_DECLARE_PRIVATE: // clang-format on
    ISrsAppConfig *config_;
    ISrsAppFactory *app_factory_;

// clang-format off
SRS_DECLARE_PRIVATE: // clang-format on
    ISrsRequest *req_;

// clang-format off
SRS_DECLARE_PRIVATE: // clang-format on
    std::string hls_entry_prefix_;
    std::string hls_path_;
    std::string hls_ts_file_;
    bool hls_cleanup_;
    bool hls_wait_keyframe_;
    std::string m3u8_dir_;
    double hls_aof_ratio_;
    // TODO: FIXME: Use TBN 1000.
    srs_utime_t hls_fragment_;
    srs_utime_t hls_window_;
    SrsAsyncCallWorker *async_;

// clang-format off
SRS_DECLARE_PRIVATE: // clang-format on
    // Whether use floor algorithm for timestamp.
    bool hls_ts_floor_;
    // The deviation in piece to adjust the fragment to be more
    // bigger or smaller.
    int deviation_ts_;
    // The previous reap floor timestamp,
    // used to detect the dup or jmp or ts.
    int64_t accept_floor_ts_;
    int64_t previous_floor_ts_;

// clang-format off
SRS_DECLARE_PRIVATE: // clang-format on
    // Whether encrypted or not
    bool hls_keys_;
    int hls_fragments_per_key_;
    // The key file name
    std::string hls_key_file_;
    // The key file path
    std::string hls_key_file_path_;
    // The key file url
    std::string hls_key_url_;
    // The key and iv.
    unsigned char key_[16];
    unsigned char iv_[16];
    // The underlayer file writer.
    ISrsFileWriter *writer_;

// clang-format off
SRS_DECLARE_PRIVATE: // clang-format on
    int sequence_no_;
    srs_utime_t max_td_;
    std::string m3u8_;
    std::string m3u8_url_;

// clang-format off
SRS_DECLARE_PRIVATE: // clang-format on
    // The available cached segments in m3u8.
    SrsFragmentWindow *segments_;
    // The current writing segment.
    SrsHlsSegment *current_;
    // The ts context, to keep cc continous between ts.
    SrsTsContext *context_;

// clang-format off
SRS_DECLARE_PRIVATE: // clang-format on
    // Latest audio codec, parsed from stream.
    SrsAudioCodecId latest_acodec_;
    // Latest audio codec, parsed from stream.
    SrsVideoCodecId latest_vcodec_;

    // Whether any TS packet has been written to the current segment. Until then the segment can adopt the video
    // codec, so its initial PMT advertises the real codec.
    bool current_written_;
    // Whether video media has been written in this publish session. From then on the segment is established: a later
    // codec change keeps the media already written and uses the regular PMT refresh. Reset when a new publish starts.
    bool video_written_in_publish_;
    // The sanitized start and high-water end in milliseconds of the audio media successfully written into the current
    // segment, or -1 before any audio write. The end is the end of the last written AAC frame. An audio-only segment
    // finalized before the first video frame reports the exact span of the audio it actually contains, independent of
    // any cached audio whose timestamp was already seen but whose media was not written yet.
    int64_t written_audio_start_ms_;
    int64_t written_audio_end_ms_;
    // Whether the last published segment was audio-only. The first video-bearing segment after it starts a new track
    // set and needs a discontinuity, even when it is opened empty after a normal reap.
    bool last_segment_audio_only_;
    // Whether any segment of this publish has been listed, so startup protection must not arm. Reset
    // on publish, not by a recovered playlist from a previous publish.
    bool published_in_publish_;

public:
    SrsHlsMuxer();
    virtual ~SrsHlsMuxer();

public:
    virtual void dispose();

public:
    virtual int sequence_no();
    virtual std::string ts_url();
    virtual srs_utime_t duration();
    virtual int deviation();

public:
    SrsAudioCodecId latest_acodec();
    void set_latest_acodec(SrsAudioCodecId v);
    SrsVideoCodecId latest_vcodec();
    void set_latest_vcodec(SrsVideoCodecId v);

public:
    // Initialize the hls muxer.
    virtual srs_error_t initialize();
    // When publish or unpublish stream. An internal publish is a reload or resume of the same
    // publisher, so it keeps the publish's listed-segment history.
    virtual srs_error_t on_publish(ISrsRequest *req, bool external_publish = true);
    virtual srs_error_t on_unpublish();
    // When publish, update the config for muxer.
    virtual srs_error_t update_config(ISrsRequest *r, std::string entry_prefix,
                                      std::string path, std::string m3u8_file, std::string ts_file,
                                      srs_utime_t fragment, srs_utime_t window, bool ts_floor, double aof_ratio,
                                      bool cleanup, bool wait_keyframe, bool keys, int fragments_per_key,
                                      std::string key_file, std::string key_file_path, std::string key_url);

// clang-format off
SRS_DECLARE_PRIVATE: // clang-format on
    virtual srs_error_t create_directories();

public:
    // Open a new segment(a new ts file)
    virtual srs_error_t segment_open();

// clang-format off
SRS_DECLARE_PRIVATE: // clang-format on
    virtual std::string generate_ts_filename();
    virtual bool is_segment_open();

public:
    virtual srs_error_t on_sequence_header();
    // Apply the video codec at the first video media frame. An unwritten segment adopts the codec. A segment holding
    // only audio written before the video media is finalized as its own audio-only entry, with its duration set to
    // the exact span of its written AAC frames, and the next segment starts with the codec and a track-change
    // discontinuity. An established segment with video media keeps its media and uses the regular PMT refresh.
    virtual srs_error_t update_video_codec(SrsVideoCodecId vcodec);
    virtual void mark_startup_video();
    // Whether segment overflow,
    // that is whether the current segment duration>=(the segment in config)
    virtual bool is_segment_overflow();
    // Whether wait keyframe to reap the ts.
    virtual bool wait_keyframe();
    // Whether segment absolutely overflow, for pure audio to reap segment,
    // that is whether the current segment duration>=2*(the segment in config)
    virtual bool is_segment_absolutely_overflow();
    // Whether a segment of this publish is already listed in the playlist.
    virtual bool has_published_segment();
    // Whether video media was actually written into a segment of this publish.
    virtual bool has_written_video();
    // Discard the current unlisted audio-only segment and open a fresh one.
    virtual bool discard_unlisted_audio();

public:
    // Whether current hls muxer is pure audio mode.
    virtual bool pure_audio();
    virtual srs_error_t flush_audio(SrsTsMessageCache *cache);
    virtual srs_error_t flush_video(SrsTsMessageCache *cache);
    // When flushing video or audio, we update the duration. But, we should also update the
    // duration before closing the segment. Keep in mind that it's fine to update the duration
    // several times using the same dts timestamp.
    void update_duration(uint64_t dts);
    // Close segment(ts).
    virtual srs_error_t segment_close();
    // Discard the in-progress segment without publishing it or changing published segments.
    virtual bool discard_segment();

// clang-format off
SRS_DECLARE_PRIVATE: // clang-format on
    // Close segment(ts). When keep_short is set, an audio-only segment shorter than the normal minimum duration is
    // still advertised so its already written media is retained; an oversized (corrupt timestamp) segment is still
    // dropped. Also clear the retained audio of the closed segment.
    virtual srs_error_t segment_close(bool keep_short);
    virtual srs_error_t do_segment_close(bool keep_short);
    virtual srs_error_t do_segment_close2(bool keep_short = false);
    virtual srs_error_t write_hls_key();
    virtual srs_error_t refresh_m3u8();
    virtual srs_error_t do_refresh_m3u8(std::string m3u8_file);
    virtual srs_error_t do_refresh_m3u8_segment(SrsHlsSegment *segment, std::stringstream &ss);
    // Check if a segment with the given URI already exists in the segments list.
    virtual bool segment_exists(const std::string &ts_url);

public:
    // HLS recover mode.
    srs_error_t recover_hls();

// clang-format off
SRS_DECLARE_PRIVATE: // clang-format on
    virtual srs_error_t do_recover_hls();
};

// Mux the HLS stream(m3u8 and m4s files).
// Generally, the m3u8 muxer only provides methods to open/close segments,
// to flush video/audio, without any mechenisms.
class SrsHlsFmp4Muxer
{
// clang-format off
SRS_DECLARE_PRIVATE: // clang-format on
    ISrsAppConfig *config_;
    ISrsAppFactory *app_factory_;

// clang-format off
SRS_DECLARE_PRIVATE: // clang-format on
    ISrsRequest *req_;

// clang-format off
SRS_DECLARE_PRIVATE: // clang-format on
    std::string hls_entry_prefix_;
    std::string hls_path_;
    std::string hls_m4s_file_;
    bool hls_cleanup_;
    bool hls_wait_keyframe_;
    std::string m3u8_dir_;
    double hls_aof_ratio_;
    // TODO: FIXME: Use TBN 1000.
    srs_utime_t hls_fragment_;
    srs_utime_t hls_window_;
    SrsAsyncCallWorker *async_;

// clang-format off
SRS_DECLARE_PRIVATE: // clang-format on
    // Whether use floor algorithm for timestamp.
    bool hls_ts_floor_;
    // The deviation in piece to adjust the fragment to be more
    // bigger or smaller.
    int deviation_ts_;
    // The previous reap floor timestamp,
    // used to detect the dup or jmp or ts.
    int64_t accept_floor_ts_;
    int64_t previous_floor_ts_;
    bool init_mp4_ready_;
    // Whether a sequence header came while no segment was open, so the next segment, the
    // first of a publish, starts with a discontinuity.
    bool sequence_header_pending_;

// clang-format off
SRS_DECLARE_PRIVATE: // clang-format on
    // Whether encrypted or not
    // TODO: fmp4 encryption is not yet implemented.
    // fmp4 support four kinds of protection scheme: 'cenc', 'cbc1', 'cens', 'cbcs'.
    // @see: https://cdn.standards.iteh.ai/samples/84637/04ebded1a92a4c8ab9be6f419a3252ed/ISO-IEC-23001-7-2023.pdf
    // But unfortunately the above link is just part of the spec, the full doc is not free.
    // And Apple's doc said HLS support unencrypted and encrypted with 'cbcs'.
    // @see: https://developer.apple.com/documentation/http-live-streaming/about-the-common-media-application-format-with-http-live-streaming-hls
    // Another Apple doc said Encrypted fmp4 content MUST contain either a Sample Encryption Box('senc'), or both a Sample Auxiliary Information
    // Sizes Box('saiz') and a Sample Auxiliary Information Offsets Box('saio').
    // @see: https://developer.apple.com/documentation/http-live-streaming/hls-authoring-specification-for-apple-devices
    bool hls_keys_;
    int hls_fragments_per_key_;
    // The key file name
    std::string hls_key_file_;
    // The key file path
    std::string hls_key_file_path_;
    // The key file url
    std::string hls_key_url_;
    // The key and iv.
    unsigned char key_[16];
    unsigned char kid_[16];
    unsigned char iv_[16];
    // Whether iv_ is made, which the init file and every segment share.
    bool iv_ready_;
    // The video codec and the bytes of each NALU length, from the video sequence header, by
    // which cbcs finds the slices to encrypt in each segment.
    SrsVideoCodecId cipher_vcodec_;
    int cipher_nalu_length_size_;
    // The underlayer file writer.
    ISrsFileWriter *writer_;

// clang-format off
SRS_DECLARE_PRIVATE: // clang-format on
    int sequence_no_;
    srs_utime_t max_td_;
    std::string m3u8_;
    std::string m3u8_url_;
    std::string init_mp4_uri_; // URI for init.mp4 in m3u8 playlist
    // The path of the init file written, which the dispose removes.
    std::string init_mp4_file_;
    int video_track_id_;
    int audio_track_id_;

// clang-format off
SRS_DECLARE_PRIVATE: // clang-format on
    // The available cached segments in m3u8.
    SrsFragmentWindow *segments_;
    // The current writing segment.
    SrsHlsM4sSegment *current_;

// clang-format off
SRS_DECLARE_PRIVATE: // clang-format on
    // Latest audio codec, parsed from stream.
    SrsAudioCodecId latest_acodec_;
    // Latest audio codec, parsed from stream.
    SrsVideoCodecId latest_vcodec_;

public:
    SrsHlsFmp4Muxer();
    virtual ~SrsHlsFmp4Muxer();

public:
    virtual void dispose();

public:
    virtual int sequence_no();
    virtual std::string m4s_url();
    virtual srs_utime_t duration();
    virtual int deviation();

public:
    SrsAudioCodecId latest_acodec();
    void set_latest_acodec(SrsAudioCodecId v);
    SrsVideoCodecId latest_vcodec();
    void set_latest_vcodec(SrsVideoCodecId v);

public:
    // Initialize the hls muxer.
    virtual srs_error_t initialize(int v_tid, int a_tid);
    // When publish or unpublish stream.
    virtual srs_error_t on_publish(ISrsRequest *req);

public:
    virtual srs_error_t write_init_mp4(SrsFormat *format, bool has_video, bool has_audio);
    virtual srs_error_t write_audio(SrsMediaPacket *shared_audio, SrsFormat *format);
    virtual srs_error_t write_video(SrsMediaPacket *shared_video, SrsFormat *format);

public:
    virtual srs_error_t on_unpublish();
    // When publish, update the config for muxer.
    virtual srs_error_t update_config(ISrsRequest *r);

// clang-format off
SRS_DECLARE_PRIVATE: // clang-format on
    virtual srs_error_t create_directories();

public:
    // Open a new segment(a new ts file)
    virtual srs_error_t segment_open(srs_utime_t basetime);

// clang-format off
SRS_DECLARE_PRIVATE: // clang-format on
    virtual std::string generate_m4s_filename();
    virtual bool is_segment_open();
    // The hls_entry_prefix and the playlist's HTTP dir that go before a file's URI, or empty.
    virtual std::string entry_prefix_uri();
    // The URI the playlist lists a file by: after the entry prefix, its path from the
    // playlist's dir, or its file name when it is outside that dir.
    virtual std::string playlist_uri(std::string fullpath);

public:
    virtual srs_error_t on_sequence_header();
    // Whether segment overflow,
    // that is whether the current segment duration>=(the segment in config)
    virtual bool is_segment_overflow();
    // Whether wait keyframe to reap the ts.
    virtual bool wait_keyframe();
    // Whether segment absolutely overflow, for pure audio to reap segment,
    // that is whether the current segment duration>=2*(the segment in config)
    virtual bool is_segment_absolutely_overflow();

public:
    // When flushing video or audio, we update the duration. But, we should also update the
    // duration before closing the segment. Keep in mind that it's fine to update the duration
    // several times using the same dts timestamp.
    virtual void update_duration(uint64_t dts);
    // Close segment.
    virtual srs_error_t segment_close(uint64_t dts);


// clang-format off
SRS_DECLARE_PRIVATE: // clang-format on
    virtual srs_error_t do_segment_close(uint64_t dts);
    virtual srs_error_t make_iv();
    virtual srs_error_t write_hls_key();
    virtual srs_error_t refresh_m3u8();
    virtual srs_error_t do_refresh_m3u8(std::string m3u8_file);
    virtual srs_error_t do_refresh_m3u8_segment(SrsHlsM4sSegment *segment, std::stringstream &ss);
};

// The base class for HLS controller
class ISrsHlsController
{
public:
    ISrsHlsController();
    virtual ~ISrsHlsController();

public:
    virtual srs_error_t initialize() = 0;
    virtual void dispose() = 0;
    // When publish or unpublish stream. An external publish is the publisher's own publish event:
    // it owns the publish epoch and pins the per-publish settings. An internal publish is an HLS
    // reload or a resume after an idle dispose of the same publisher, so it keeps that epoch.
    virtual srs_error_t on_publish(ISrsRequest *req, bool external_publish = true) = 0;
    virtual srs_error_t on_unpublish(bool external_publish = true) = 0;
    // As an idle dispose may have suspended the HLS and left enabled false, a true external
    // disconnect still ends this publisher's epoch without repeating media teardown or dispose.
    virtual void on_external_disconnect() = 0;
    // Keep the publish start, context id and startup settings of a deferred external publish that
    // the periodic cycle or a media callback starts later. The shared publish path has no way to
    // know when the source accepted it, so it passes those values here after the epoch started.
    // Controllers without a timed publish epoch ignore it.
    virtual void use_pending_publish_epoch(srs_utime_t start, std::string cid, srs_utime_t audio_max_duration,
                                           srs_utime_t video_timeout)
    {
    }

public:
    // Regular periodic handling, for deadlines that must fire even without new media.
    virtual srs_error_t cycle() = 0;
    virtual srs_error_t write_audio(SrsMediaPacket *shared_audio, SrsFormat *format) = 0;
    virtual srs_error_t write_video(SrsMediaPacket *shared_video, SrsFormat *format) = 0;

public:
    virtual srs_error_t on_sequence_header(SrsMediaPacket *msg, SrsFormat *format) = 0;
    virtual int sequence_no() = 0;
    // TODO: maybe rename to segment_url?
    virtual std::string ts_url() = 0;
    virtual srs_utime_t duration() = 0;
    virtual int deviation() = 0;
};

// The hls stream cache,
// use to cache hls stream and flush to hls muxer.
//
// When write stream to ts file:
// video frame will directly flush to M3u8Muxer,
// audio frame need to cache, because it's small and flv tbn problem.
//
// Whatever, the Hls cache used to cache video/audio,
// and flush video/audio to m3u8 muxer if needed.
//
// About the flv tbn problem:
//   flv tbn is 1/1000, ts tbn is 1/90000,
//   when timestamp convert to flv tbn, it will loose precise,
//   so we must gather audio frame together, and recalc the timestamp @see SrsTsAacJitter,
//   we use a aac jitter to correct the audio pts.
// TODO: Rename to SrsHlsTsController, for TS file only.
class SrsHlsController : public ISrsHlsController
{
// clang-format off
SRS_DECLARE_PRIVATE: // clang-format on
    ISrsAppConfig *config_;

// clang-format off
SRS_DECLARE_PRIVATE: // clang-format on
    // The HLS muxer to reap ts and m3u8.
    // The TS is cached to SrsTsMessageCache then flush to ts segment.
    ISrsHlsMuxer *muxer_;
    // The TS cache
    SrsTsMessageCache *tsmc_;

    // If the diff=dts-previous_audio_dts is about 23,
    // that's the AAC samples is 1024, and we use the samples to calc the dts.
    int64_t previous_audio_dts_;
    // The total aac samples.
    uint64_t aac_samples_;
    // Whether directly turn FLV timestamp to TS DTS.
    bool hls_dts_directly_;

// clang-format off
SRS_DECLARE_PRIVATE: // clang-format on
    // The startup AAC aggregates of this publish retained before the first video media frame, with
    // their original DTS/PTS/end timestamps and ADTS payload, in media order. They are not written
    // while they stay within the bound, so the segment can adopt the actual video codec and start with
    // both tracks when the first video frame arrives. When the bound is reached first, they are handed
    // to the ordinary audio flow, which keeps its existing grouping, packet order and thresholds.
    std::vector<SrsTsMessage *> startup_audio_;
    // Whether the startup audio is still retained for this publish.
    bool startup_audio_active_;
    // Whether the retained startup audio left an actual nonempty pending tail in the ordinary flow and
    // that tail has not been written yet. A write failure while it is armed may have partially written
    // the tail, so it takes the same discard as the retained groups instead of a later replay. It is
    // cleared whenever that tail is removed or successfully consumed.
    bool startup_cut_pending_;
    // The media span and the payload bytes of the retained startup audio, including the aggregate still
    // being cached. They bound the retention even for duplicate, backward or invalid timestamps.
    int64_t startup_audio_min_dts_;
    int64_t startup_audio_max_dts_;
    size_t startup_audio_bytes_;

// clang-format off
    SRS_DECLARE_PRIVATE: // clang-format on
    // The settings of this publish, fixed at on_publish. The timeout is 0 when protection is off.
    srs_utime_t startup_video_timeout_;
    srs_utime_t startup_audio_max_duration_;
    // The publish start and stream URL, for the structured timeout and recovery alarms.
    srs_utime_t startup_publish_start_;
    std::string startup_stream_url_;
    // The trace identifier captured at the external publish. The timer coroutine and the publisher
    // coroutine have different context ids, so the alarms use the publisher's own id.
    std::string startup_publish_cid_;
    // Whether this publish has a valid video config header and no listed segment yet, so audio is
    // retained and never published as a pure-audio first segment until a decodable video arrives.
    bool startup_video_protect_;
    // The codec and config bytes of the video sequence header that armed the wait. A different
    // config while waiting replaces the pre-change retained data instead of mixing both.
    std::string startup_video_config_;
    // Whether the first-frame deadline alarm was logged once for this publish.
    bool startup_video_timeout_logged_;
    // Whether the deadline passed, so a later keyframe logs its recovery with its media time.
    bool startup_video_timed_out_;
    // Whether the first decodable video was written into a segment of this publish.
    bool startup_video_written_;

public:
    SrsHlsController();
    virtual ~SrsHlsController();

public:
    virtual srs_error_t initialize();
    virtual void dispose();
    virtual srs_error_t cycle();
    virtual int sequence_no();
    virtual std::string ts_url();
    virtual srs_utime_t duration();
    virtual int deviation();

public:
    // When publish or unpublish stream.
    virtual srs_error_t on_publish(ISrsRequest *req, bool external_publish = true);
    virtual srs_error_t on_unpublish(bool external_publish = true);
    // End the epoch of an external disconnect after an idle dispose suspended the HLS.
    virtual void on_external_disconnect();
    // Adopt the accepted publish's own monotonic start, publisher id and startup settings for the
    // timed epoch.
    virtual void use_pending_publish_epoch(srs_utime_t start, std::string cid, srs_utime_t audio_max_duration,
                                           srs_utime_t video_timeout);
    // When get sequence header,
    // must write a #EXT-X-DISCONTINUITY to m3u8.
    // @see: hls-m3u8-draft-pantos-http-live-streaming-12.txt
    // @see: 3.4.11.  EXT-X-DISCONTINUITY
    virtual srs_error_t on_sequence_header(SrsMediaPacket *shared_audio, SrsFormat *format);
    // write audio to cache, if need to flush, flush to muxer.
    virtual srs_error_t write_audio(SrsMediaPacket *shared_audio, SrsFormat *format);
    // write video to muxer.
    virtual srs_error_t write_video(SrsMediaPacket *shared_video, SrsFormat *format);

// clang-format off
SRS_DECLARE_PRIVATE: // clang-format on
    // Reopen the muxer for a new hls segment,
    // close current segment, open a new segment,
    // then write the key frame to the new segment.
    // so, user must reap_segment then flush_video to hls muxer.
    virtual srs_error_t reap_segment();

// clang-format off
SRS_DECLARE_PRIVATE: // clang-format on
    // Reset the startup video protection state of a new or ended publish.
    virtual void reset_startup_video();
    // Arm the protection at a valid video config header of this publish. Discard any audio already
    // written into the unlisted segment and keep retaining the audio that is still unwritten.
    virtual void arm_startup_video();
    // Whether a video config header of this publish may arm the protection.
    virtual bool can_arm_startup_video();
    // Whether the video packet on this format carries a structurally usable AVC avcC or HEVC hvcC
    // decoder configuration, not only nonempty extra bytes.
    virtual bool is_usable_video_config(SrsFormat *format);
    // The codec and config bytes of a video sequence header, to tell a duplicate from a change.
    virtual std::string video_config_identity(SrsFormat *format);
    // Discard the in-progress temporary segment and open a fresh one for later media. Published
    // history is untouched.
    virtual void reopen_after_discard();
    // Enforce the first-frame deadline on the monotonic publish clock. Returns true when this call
    // is the one that observed the deadline and discarded the unpublished startup data.
    virtual bool check_startup_video_deadline();
    // Check whether this frame is a real AVC IDR or HEVC IRAP with media payload. A config header,
    // an ordinary frame or a lone FLV keyframe flag is not enough.
    virtual bool is_startup_video_frame(SrsParsedVideoPacket *frame, SrsFormat *format);
    // Remove retained startup audio too far from the actual keyframe media time, preserving the
    // timestamps and order of the audio that remains.
    virtual void trim_startup_audio_for_video(int64_t video_dts);
    // Evict the oldest retained startup audio until both the media-span and byte bounds hold.
    virtual void evict_startup_audio();
    // Recompute the retained media-span and byte tracking from the groups and the pending aggregate.
    virtual void recompute_startup_audio_tracking();
    // Add one retained message to the media-span and byte tracking.
    virtual void add_startup_audio_tracking(SrsTsMessage *msg);
    // The startup audio media-span bound in 90kHz ticks for this publish.
    virtual int64_t startup_audio_max_duration_ticks();
    // Free the retained startup audio of a publisher that ended, without publishing it.
    virtual void discard_startup_audio();
    // Free the retained startup audio and reset its tracking, as a new publish and dispose do.
    virtual void reset_startup_audio();
    // Reset only the media-span and byte tracking, after the retained audio is handed to the flow.
    virtual void reset_startup_audio_tracking();
    // Whether the retained startup audio plus the aggregate still cached exceeds the media-span or
    // byte bound.
    virtual bool is_startup_audio_over_bound();
    // Whether retaining the startup audio until a first video frame at the given DTS would exceed the
    // bound, so a video that arrives after a gap releases the audio to the ordinary flow first.
    virtual bool is_startup_audio_over_bound_at(int64_t video_dts);
    // Write the retained startup audio through the ordinary audio flow, in media order. The muxer
    // takes ownership of a message it writes; empty messages are freed without interrupting the
    // drain. A write failure may have written a prefix of the group, so the in-progress temp segment
    // and all media still owned by this publication are discarded and are never replayed.
    virtual srs_error_t flush_startup_audio();
    // Write the aggregate still cached for the startup handoff. An empty aggregate is freed. A write
    // failure discards the in-progress segment and the startup media like flush_startup_audio.
    virtual srs_error_t flush_pending_startup_audio();
    // Release all media owned by a failed attempt and discard the in-progress temp segment without
    // publishing it or touching published segments, so end-of-stream and republish cannot retry a
    // partially written file or reuse stale media.
    virtual void discard_startup_media();
};

// HLS controller for fMP4 (.m4s) segments with init.mp4.
// Direct sample processing without caching, simpler than TS controller.
class SrsHlsMp4Controller : public ISrsHlsController
{
// clang-format off
SRS_DECLARE_PRIVATE: // clang-format on
    ISrsAppConfig *config_;

// clang-format off
SRS_DECLARE_PRIVATE: // clang-format on
    bool has_video_sh_;
    bool has_audio_sh_;

// clang-format off
SRS_DECLARE_PRIVATE: // clang-format on
    int video_track_id_;
    int audio_track_id_;

// clang-format off
SRS_DECLARE_PRIVATE: // clang-format on
    // Current audio dts.
    uint64_t audio_dts_;
    // Current video dts.
    uint64_t video_dts_;

// clang-format off
SRS_DECLARE_PRIVATE: // clang-format on
    ISrsRequest *req_;

// clang-format off
SRS_DECLARE_PRIVATE: // clang-format on
    SrsHlsFmp4Muxer *muxer_;

public:
    SrsHlsMp4Controller();
    virtual ~SrsHlsMp4Controller();

public:
    virtual srs_error_t initialize();
    virtual void dispose();
    // The startup video deadline only applies to TS HLS, so fMP4 has no periodic work.
    virtual srs_error_t cycle();
    // When publish or unpublish stream.
    virtual srs_error_t on_publish(ISrsRequest *req, bool external_publish = true);
    virtual srs_error_t on_unpublish(bool external_publish = true);
    // fMP4 has no startup video deadline or publish epoch to release.
    virtual void on_external_disconnect();
    virtual srs_error_t write_audio(SrsMediaPacket *shared_audio, SrsFormat *format);
    virtual srs_error_t write_video(SrsMediaPacket *shared_video, SrsFormat *format);

public:
    virtual srs_error_t on_sequence_header(SrsMediaPacket *shared_audio, SrsFormat *format);
    virtual int sequence_no();
    virtual std::string ts_url();
    virtual srs_utime_t duration();
    virtual int deviation();
};

// The HLS interface.
class ISrsHls
{
public:
    ISrsHls();
    virtual ~ISrsHls();

public:
    virtual srs_error_t initialize(ISrsOriginHub *h, ISrsRequest *r) = 0;
    virtual srs_error_t on_audio(SrsMediaPacket *shared_audio, SrsFormat *format) = 0;
    virtual srs_error_t on_video(SrsMediaPacket *shared_video, SrsFormat *format) = 0;
    virtual srs_error_t on_publish() = 0;
    virtual void on_unpublish() = 0;

public:
    virtual void dispose() = 0;
    virtual srs_error_t cycle() = 0;
    virtual srs_utime_t cleanup_delay() = 0;
};

// Transmux RTMP stream to HLS(m3u8 and ts,fmp4).
// TODO: FIXME: add utest for hls.
class SrsHls : public ISrsHls
{
// clang-format off
SRS_DECLARE_PRIVATE: // clang-format on
    ISrsAppConfig *config_;

// clang-format off
SRS_DECLARE_PRIVATE: // clang-format on
    ISrsHlsController *controller_;

// clang-format off
SRS_DECLARE_PRIVATE: // clang-format on
    ISrsRequest *req_;
    // Whether the HLS is enabled.
    bool enabled_;
    // Whether the HLS stream is able to be disposed.
    bool disposable_;
    // Whether the HLS stream is unpublishing.
    bool unpublishing_;
    // Whether the HLS is suspended: hls_dispose disposed it while the stream
    // is still published, so the next media resumes it.
    bool suspended_;
    // Whether this publisher left with a true external disconnect. It may interleave with the
    // internal idle dispose while on_unpublish(false) yields in the async worker stop/join, so the
    // cycle must not suspend the HLS for a publisher that is gone.
    bool external_disconnect_;
    // Whether the controller epoch of that disconnect still needs to be released by the in-flight
    // internal teardown. It is cleared exactly once, by that teardown or by a later external call.
    bool external_disconnect_pending_;
    // Whether a true external publish was accepted while the previous publisher's teardown or
    // muxer disposal still owned the controller. The source can accept it because the previous
    // publisher's own unpublish completed, but HLS must start it only after that internal work
    // returns and give it its own epoch. A pending publisher that leaves before then is cancelled.
    bool pending_publish_;
    // The monotonic start, publisher context id and startup settings recorded when the source
    // accepted that pending external publish. Its epoch keeps the publisher's own clock, alarms and
    // pinned configuration even when a later cycle starts it after the global config changed.
    srs_utime_t pending_publish_start_;
    std::string pending_publish_cid_;
    srs_utime_t pending_publish_audio_max_duration_;
    srs_utime_t pending_publish_video_timeout_;
    // Whether the muxer is being disposed after an internal teardown. Media during the disposal must
    // not start a pending publish against the muxer that is going away.
    bool disposing_;
    // Whether requires HLS to do reload asynchronously.
    bool async_reload_;
    bool reloading_;
    // To detect heartbeat and dispose it if configured.
    srs_utime_t last_update_time_;

// clang-format off
SRS_DECLARE_PRIVATE: // clang-format on
    ISrsOriginHub *hub_;
    SrsRtmpJitter *jitter_;
    SrsPithyPrint *pprint_;

public:
    SrsHls();
    virtual ~SrsHls();

public:
    virtual void async_reload();

// clang-format off
SRS_DECLARE_PRIVATE: // clang-format on
    srs_error_t reload();
    srs_error_t do_reload(int *reloading, int *reloaded, int *refreshed);
    // Start the HLS again for the media of a stream disposed while published.
    srs_error_t resume();
    // Start an accepted external publish that waited for the old epoch's teardown or disposal to
    // finish. It starts a fresh epoch and replays the new publisher's cached sequence headers.
    srs_error_t start_pending_publish();
    // Publish or unpublish the controller. An external event is the publisher's own publish;
    // internal events are a reload or the dispose/resume of the same publisher.
    srs_error_t publish_controller(bool external_publish);
    void unpublish_controller(bool external_publish);

public:
    virtual void dispose();
    virtual srs_error_t cycle();
    srs_utime_t cleanup_delay();

public:
    // Initialize the hls by handler and source.
    virtual srs_error_t initialize(ISrsOriginHub *h, ISrsRequest *r);
    // Publish stream event, continue to write the m3u8,
    // for the muxer object not destroyed.
    // @param fetch_sequence_header whether fetch sequence from source.
    virtual srs_error_t on_publish();
    // The unpublish event, only close the muxer, donot destroy the
    // muxer, for when we continue to publish, the m3u8 will continue.
    virtual void on_unpublish();
    // Mux the audio packets to ts.
    // @param shared_audio, directly ptr, copy it if need to save it.
    virtual srs_error_t on_audio(SrsMediaPacket *shared_audio, SrsFormat *format);
    // Mux the video packets to ts.
    // @param shared_video, directly ptr, copy it if need to save it.
    // @param is_sps_pps whether the video is h.264 sps/pps.
    // TODO: FIXME: Remove param is_sps_pps.
    virtual srs_error_t on_video(SrsMediaPacket *shared_video, SrsFormat *format);

// clang-format off
SRS_DECLARE_PRIVATE: // clang-format on
    virtual void hls_show_mux_log();
};

#endif
