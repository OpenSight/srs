//
// Copyright (c) 2013-2025 The SRS Authors
//
// SPDX-License-Identifier: MIT
//

#include <srs_app_hls.hpp>

#include <algorithm>
#include <fcntl.h>
#include <math.h>
#include <sstream>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <unistd.h>
using namespace std;

#include <openssl/rand.h>
#include <srs_app_config.hpp>
#include <srs_app_factory.hpp>
#include <srs_app_http_hooks.hpp>
#include <srs_app_rtmp_source.hpp>
#include <srs_app_utility.hpp>
#include <srs_core_autofree.hpp>
#include <srs_kernel_codec.hpp>
#include <srs_kernel_buffer.hpp>
#include <srs_kernel_error.hpp>
#include <srs_kernel_file.hpp>
#include <srs_kernel_mp4.hpp>
#include <srs_kernel_pithy_print.hpp>
#include <srs_kernel_ts.hpp>
#include <srs_kernel_utility.hpp>
#include <srs_protocol_amf0.hpp>
#include <srs_protocol_format.hpp>
#include <srs_protocol_http_stack.hpp>
#include <srs_protocol_rtmp_stack.hpp>
#include <srs_protocol_stream.hpp>

// drop the segment when duration of ts too small.
// TODO: FIXME: Refine to time unit.
#define SRS_HLS_SEGMENT_MIN_DURATION (100 * SRS_UTIME_MILLISECONDS)

// fragment plus the deviation percent.
#define SRS_HLS_FLOOR_REAP_PERCENT 0.3
// reset the piece id when deviation overflow this.
#define SRS_JUMP_WHEN_PIECE_DEVIATION 20

// The startup AAC that arrives before the first video media frame is retained up to this media span
// and these payload bytes. Within the bound it is written with the first video frame into one segment,
// whose first PMT declares both actual tracks. Beyond it, the audio is handed to the ordinary flow, so
// a truly late video still starts a track-change entry. The span covers the observed 0.746s and 1.493s
// prefixes and the 1.943s disconnect regression.
#define SRS_HLS_STARTUP_AUDIO_MAX_DURATION_MS 2000
#define SRS_HLS_STARTUP_AUDIO_MAX_BYTES (512 * 1024)

// Build the full key URL by appending key_file to hls_key_url with proper query string handling.
// If hls_key_url contains query string like "http://localhost:8080/?token=abc",
// the result will be "http://localhost:8080/live/livestream-0.key?token=abc"
// @param hls_key_url The base URL which may contain query string
// @param key_file The key file path like "live/livestream-0.key"
// @return The full key URL with query string properly appended
string srs_hls_build_key_url(const string &hls_key_url, const string &key_file)
{
    if (hls_key_url.empty()) {
        return key_file;
    }

    // Find the query string separator
    size_t pos = hls_key_url.find("?");
    if (pos != string::npos) {
        // URL contains query string, split and rebuild
        // Example: "http://localhost:8080/?token=abc" + "live/livestream-0.key"
        // Result: "http://localhost:8080/live/livestream-0.key?token=abc"
        string base_url = hls_key_url.substr(0, pos);
        string query_string = hls_key_url.substr(pos); // Include the '?'
        return base_url + key_file + query_string;
    }

    // No query string, simple concatenation
    return hls_key_url + key_file;
}

// Build the key URI of the playlist. With no hls_key_url, the URI is the key file's path from
// the playlist's dir, so it resolves to the key wherever the playlist is served; a key outside
// that dir keeps the key file's path.
// @param key_file_path The dir on disk the key file is written in, hls_key_file_path.
// @param m3u8_dir The dir on disk of the playlist.
string srs_hls_build_key_uri(const string &hls_key_url, const string &key_file_path, const string &key_file, const string &m3u8_dir)
{
    if (!hls_key_url.empty()) {
        return srs_hls_build_key_url(hls_key_url, key_file);
    }

    string key_fullpath = key_file_path + "/" + key_file;
    string dir = m3u8_dir + "/";
    if (srs_strings_starts_with(key_fullpath, dir)) {
        return key_fullpath.substr(dir.length());
    }
    return key_file;
}

SrsHlsSegment::SrsHlsSegment(SrsTsContext *c, SrsAudioCodecId ac, SrsVideoCodecId vc, ISrsFileWriter *w)
{
    sequence_no_ = 0;
    writer_ = w;
    tscw_ = new SrsTsContextWriter(writer_, c, ac, vc);
    memset(iv_, 0, 16);
    encrypted_ = false;
    discontinuity_ = false;
    startup_video_ = false;
}

SrsHlsSegment::~SrsHlsSegment()
{
    srs_freep(tscw_);
}

void SrsHlsSegment::config_cipher(unsigned char *key, unsigned char *iv)
{
    memcpy(this->iv_, iv, 16);
    encrypted_ = true;

    SrsEncFileWriter *fw = dynamic_cast<SrsEncFileWriter *>(writer_);
    srs_assert(fw);
    fw->config_cipher(key, iv);
}

// LCOV_EXCL_START
srs_error_t SrsHlsSegment::rename()
{
    if (true) {
        std::stringstream ss;
        ss << srsu2msi(duration());
        uri_ = srs_strings_replace(uri_, "[duration]", ss.str());
    }

    return SrsFragment::rename();
}
// LCOV_EXCL_STOP

SrsInitMp4Segment::SrsInitMp4Segment(ISrsFileWriter *fw)
{
    fw_ = fw;
    const_iv_size_ = 0;
}

SrsInitMp4Segment::~SrsInitMp4Segment()
{
    fw_->close();
}

srs_error_t SrsInitMp4Segment::config_cipher(unsigned char *kid, unsigned char *const_iv, uint8_t const_iv_size)
{
    if (const_iv_size != 8 && const_iv_size != 16) {
        return srs_error_new(ERROR_MP4_BOX_STRING, "invalidate const_iv_size=%d", const_iv_size);
    }

    memcpy(kid_, kid, 16);
    memcpy(const_iv_, const_iv, const_iv_size);
    const_iv_size_ = const_iv_size;

    // CBCS encryption: For example, 1 encrypt block, 9 skip blocks (10% encryption)
    init_.config_encryption(1, 9, kid_, const_iv, const_iv_size);

    return srs_success;
}

srs_error_t SrsInitMp4Segment::write(SrsFormat *format, int v_tid, int a_tid)
{
    srs_error_t err = srs_success;

    if ((err = init_encoder()) != srs_success) {
        return srs_error_wrap(err, "init encoder");
    }

    if ((err = init_.write(format, v_tid, a_tid)) != srs_success) {
        return srs_error_wrap(err, "write init");
    }

    return err;
}

srs_error_t SrsInitMp4Segment::write_video_only(SrsFormat *format, int v_tid)
{
    srs_error_t err = srs_success;

    if ((err = init_encoder()) != srs_success) {
        return srs_error_wrap(err, "init encoder");
    }

    if ((err = init_.write(format, true, v_tid)) != srs_success) {
        return srs_error_wrap(err, "write init");
    }

    return err;
}

srs_error_t SrsInitMp4Segment::write_audio_only(SrsFormat *format, int a_tid)
{
    srs_error_t err = srs_success;

    if ((err = init_encoder()) != srs_success) {
        return srs_error_wrap(err, "init encoder");
    }

    if ((err = init_.write(format, false, a_tid)) != srs_success) {
        return srs_error_wrap(err, "write init");
    }

    return err;
}

srs_error_t SrsInitMp4Segment::init_encoder()
{
    srs_error_t err = srs_success;

    srs_assert(!fullpath().empty());

    string path_tmp = tmppath();
    if ((err = fw_->open(path_tmp)) != srs_success) {
        return srs_error_wrap(err, "Open init mp4 failed, path=%s", path_tmp.c_str());
    }

    if ((err = init_.initialize(fw_)) != srs_success) {
        return srs_error_wrap(err, "init");
    }

    return err;
}

SrsHlsM4sSegment::SrsHlsM4sSegment(ISrsFileWriter *fw)
{
    fw_ = fw;
    sequence_no_ = 0;
    memset(iv_, 0, 16);
    encrypted_ = false;
}

SrsHlsM4sSegment::~SrsHlsM4sSegment()
{
}

srs_error_t SrsHlsM4sSegment::initialize(int64_t time, uint32_t v_tid, uint32_t a_tid, int sequence_number, std::string m4s_path)
{
    srs_error_t err = srs_success;

    set_path(m4s_path);

    set_number(sequence_number);
    if ((err = create_dir()) != srs_success) {
        return srs_error_wrap(err, "create hls m4s segment dir.");
    }

    if ((err = fw_->open(tmppath())) != srs_success) {
        return srs_error_wrap(err, "open hls m4s segment tmp file.");
    }

    if ((err = enc_.initialize(fw_, sequence_number, time, v_tid, a_tid)) != srs_success) {
        return srs_error_wrap(err, "initialize SrsFmp4SegmentEncoder");
    }

    return err;
}

void SrsHlsM4sSegment::config_cipher(unsigned char *key, unsigned char *iv)
{
    // TODO: set key and iv to mp4 box
    enc_.config_cipher(key, iv);
    memcpy(this->iv_, iv, 16);
    encrypted_ = true;
}

void SrsHlsM4sSegment::config_video_cipher(SrsVideoCodecId codec, int nalu_length_size)
{
    enc_.config_video_cipher(codec, nalu_length_size);
}

srs_error_t SrsHlsM4sSegment::write(SrsMediaPacket *shared_msg, SrsFormat *format)
{
    srs_error_t err = srs_success;

    if (shared_msg->is_audio()) {
        uint8_t *sample = (uint8_t *)format->raw_;
        uint32_t nb_sample = (uint32_t)format->nb_raw_;

        uint32_t dts = (uint32_t)shared_msg->timestamp_;
        if ((err = enc_.write_sample(SrsMp4HandlerTypeSOUN, 0x00, dts, dts, sample, nb_sample)) != srs_success) {
            return srs_error_wrap(err, "m4s segment write audio sample");
        }
    } else if (shared_msg->is_video()) {
        SrsVideoAvcFrameType frame_type = format->video_->frame_type_;
        uint32_t cts = (uint32_t)format->video_->cts_;

        uint32_t dts = (uint32_t)shared_msg->timestamp_;
        uint32_t pts = dts + cts;

        uint8_t *sample = (uint8_t *)format->raw_;
        uint32_t nb_sample = (uint32_t)format->nb_raw_;
        if ((err = enc_.write_sample(SrsMp4HandlerTypeVIDE, frame_type, dts, pts, sample, nb_sample)) != srs_success) {
            return srs_error_wrap(err, "m4s segment write video sample");
        }
    } else {
        srs_trace("the sample m4s segment write is neither video nor audio sample.");
        return err;
    }

    append(shared_msg->timestamp_);

    return err;
}

srs_error_t SrsHlsM4sSegment::reap(uint64_t dts)
{
    srs_error_t err = srs_success;

    if ((err = enc_.flush(dts)) != srs_success) {
        return srs_error_wrap(err, "m4s flush encoder.");
    }

    fw_->close();

    if ((err = rename()) != srs_success) {
        return srs_error_wrap(err, "m4s segment rename.");
    }

    return err;
}

SrsDvrAsyncCallOnHls::SrsDvrAsyncCallOnHls(SrsContextId c, ISrsRequest *r, string p, string t, string m, string mu, int s, srs_utime_t d)
{
    req_ = r->copy();
    cid_ = c;
    path_ = p;
    ts_url_ = t;
    m3u8_ = m;
    m3u8_url_ = mu;
    seq_no_ = s;
    duration_ = d;

    config_ = _srs_config;
    hooks_ = _srs_hooks;
}

SrsDvrAsyncCallOnHls::~SrsDvrAsyncCallOnHls()
{
    srs_freep(req_);

    config_ = NULL;
    hooks_ = NULL;
}

srs_error_t SrsDvrAsyncCallOnHls::call()
{
    srs_error_t err = srs_success;

    if (!config_->get_vhost_http_hooks_enabled(req_->vhost_)) {
        return err;
    }

    // the http hooks will cause context switch,
    // so we must copy all hooks for the on_connect may freed.
    // @see https://github.com/ossrs/srs/issues/475
    vector<string> hooks;

    if (true) {
        SrsConfDirective *conf = config_->get_vhost_on_hls(req_->vhost_);

        if (!conf) {
            return err;
        }

        hooks = conf->args_;
    }

    for (int i = 0; i < (int)hooks.size(); i++) {
        std::string url = hooks.at(i);
        if ((err = hooks_->on_hls(cid_, url, req_, path_, ts_url_, m3u8_, m3u8_url_, seq_no_, duration_)) != srs_success) {
            return srs_error_wrap(err, "callback on_hls %s", url.c_str());
        }
    }

    return err;
}

string SrsDvrAsyncCallOnHls::to_string()
{
    return "on_hls: " + path_;
}

SrsDvrAsyncCallOnHlsNotify::SrsDvrAsyncCallOnHlsNotify(SrsContextId c, ISrsRequest *r, string u)
{
    cid_ = c;
    req_ = r->copy();
    ts_url_ = u;

    config_ = _srs_config;
    hooks_ = _srs_hooks;
}

SrsDvrAsyncCallOnHlsNotify::~SrsDvrAsyncCallOnHlsNotify()
{
    srs_freep(req_);

    config_ = NULL;
    hooks_ = NULL;
}

srs_error_t SrsDvrAsyncCallOnHlsNotify::call()
{
    srs_error_t err = srs_success;

    if (!config_->get_vhost_http_hooks_enabled(req_->vhost_)) {
        return err;
    }

    // the http hooks will cause context switch,
    // so we must copy all hooks for the on_connect may freed.
    // @see https://github.com/ossrs/srs/issues/475
    vector<string> hooks;

    if (true) {
        SrsConfDirective *conf = config_->get_vhost_on_hls_notify(req_->vhost_);

        if (!conf) {
            return err;
        }

        hooks = conf->args_;
    }

    int nb_notify = config_->get_vhost_hls_nb_notify(req_->vhost_);
    for (int i = 0; i < (int)hooks.size(); i++) {
        std::string url = hooks.at(i);
        if ((err = hooks_->on_hls_notify(cid_, url, req_, ts_url_, nb_notify)) != srs_success) {
            return srs_error_wrap(err, "callback on_hls_notify %s", url.c_str());
        }
    }

    return err;
}

string SrsDvrAsyncCallOnHlsNotify::to_string()
{
    return "on_hls_notify: " + ts_url_;
}

SrsHlsFmp4Muxer::SrsHlsFmp4Muxer()
{
    req_ = NULL;
    hls_fragment_ = hls_window_ = 0;
    hls_aof_ratio_ = 1.0;
    deviation_ts_ = 0;
    hls_cleanup_ = true;
    hls_wait_keyframe_ = true;
    previous_floor_ts_ = 0;
    accept_floor_ts_ = 0;
    hls_ts_floor_ = false;
    max_td_ = 0;
    writer_ = NULL;
    sequence_no_ = 0;
    current_ = NULL;
    hls_keys_ = false;
    hls_fragments_per_key_ = 0;
    async_ = new SrsAsyncCallWorker();
    segments_ = new SrsFragmentWindow();
    latest_acodec_ = SrsAudioCodecIdForbidden;
    latest_vcodec_ = SrsVideoCodecIdForbidden;
    video_track_id_ = 0;
    audio_track_id_ = 0;
    init_mp4_ready_ = false;
    sequence_header_pending_ = false;

    memset(key_, 0, 16);
    memset(kid_, 0, 16);
    memset(iv_, 0, 16);
    iv_ready_ = false;
    cipher_vcodec_ = SrsVideoCodecIdAVC;
    cipher_nalu_length_size_ = 4;

    config_ = _srs_config;
    app_factory_ = _srs_app_factory;
}

SrsHlsFmp4Muxer::~SrsHlsFmp4Muxer()
{
    srs_freep(segments_);
    srs_freep(current_);
    srs_freep(req_);
    srs_freep(async_);
    srs_freep(writer_);

    config_ = NULL;
    app_factory_ = NULL;
}

void SrsHlsFmp4Muxer::dispose()
{
    srs_error_t err = srs_success;

    segments_->dispose();

    if (current_) {
        if ((err = current_->unlink_tmpfile()) != srs_success) {
            srs_warn("Unlink tmp ts failed %s", srs_error_desc(err).c_str());
            srs_freep(err);
        }
        srs_freep(current_);
    }

    SrsUniquePtr<SrsPath> path(app_factory_->create_path());
    if (path->exists(m3u8_)) {
        if ((err = path->unlink(m3u8_)) != srs_success) {
            srs_warn("dispose: ignore remove m3u8 failed, %s", srs_error_desc(err).c_str());
            srs_freep(err);
        }
    }

    // The init file, by the path write_init_mp4 wrote it to.
    if (!init_mp4_file_.empty() && path->exists(init_mp4_file_)) {
        if ((err = path->unlink(init_mp4_file_)) != srs_success) {
            srs_warn("dispose: ignore remove init mp4 failed, %s", srs_error_desc(err).c_str());
            srs_freep(err);
        }
    }
    init_mp4_file_ = "";

    srs_trace("gracefully dispose hls %s", req_ ? req_->get_stream_url().c_str() : "");
}

int SrsHlsFmp4Muxer::sequence_no()
{
    return sequence_no_;
}

std::string SrsHlsFmp4Muxer::m4s_url()
{
    return current_ ? current_->uri_ : "";
}

srs_utime_t SrsHlsFmp4Muxer::duration()
{
    return current_ ? current_->duration() : 0;
}

int SrsHlsFmp4Muxer::deviation()
{
    // no floor, no deviation.
    if (!hls_ts_floor_) {
        return 0;
    }

    return deviation_ts_;
}

SrsAudioCodecId SrsHlsFmp4Muxer::latest_acodec()
{
    return latest_acodec_;
}

void SrsHlsFmp4Muxer::set_latest_acodec(SrsAudioCodecId v)
{
    latest_acodec_ = v;
}

SrsVideoCodecId SrsHlsFmp4Muxer::latest_vcodec()
{
    return latest_vcodec_;
}

void SrsHlsFmp4Muxer::set_latest_vcodec(SrsVideoCodecId v)
{
    latest_vcodec_ = v;
}

// CRITICAL: This method is called AFTER the source has been added to the source pool
// in the fetch_or_create pattern (see PR 4449).
//
// IMPORTANT: All field initialization in this method MUST NOT cause coroutine context switches.
// This prevents the race condition where multiple coroutines could create duplicate sources
// for the same stream when context switches occurred during initialization.
srs_error_t SrsHlsFmp4Muxer::initialize(int v_tid, int a_tid)
{
    video_track_id_ = v_tid;
    audio_track_id_ = a_tid;

    return srs_success;
}

srs_error_t SrsHlsFmp4Muxer::on_publish(ISrsRequest *req)
{
    srs_error_t err = srs_success;

    if ((err = async_->start()) != srs_success) {
        return srs_error_wrap(err, "async start");
    }

    return err;
}

srs_error_t SrsHlsFmp4Muxer::write_init_mp4(SrsFormat *format, bool has_video, bool has_audio)
{
    srs_error_t err = srs_success;

    std::string vhost = req_->vhost_;
    std::string stream = req_->stream_;
    std::string app = req_->app_;

    // Get init.mp4 file template from configuration
    std::string init_file = config_->get_hls_init_file(vhost);
    init_file = srs_path_build_stream(init_file, vhost, app, stream);

    std::string hls_path = config_->get_hls_path(vhost);
    std::string filepath = hls_path + "/" + init_file;

    // Create directory for the init file
    SrsPath path;
    std::string init_dir = path.filepath_dir(filepath);
    if ((err = path.mkdir_all(init_dir)) != srs_success) {
        return srs_error_wrap(err, "Create init mp4 dir failed, dir=%s", init_dir.c_str());
    }

    // The init file has a writer of its own: an audio sequence header after the first video
    // frame, such as an MP3 stream's first frame, writes it again while a segment is open.
    SrsUniquePtr<ISrsFileWriter> init_writer(app_factory_->create_file_writer());
    SrsUniquePtr<SrsInitMp4Segment> init_mp4(new SrsInitMp4Segment(init_writer.get()));

    init_mp4->set_path(filepath);

    if (hls_keys_) {
        if ((err = make_iv()) != srs_success) {
            return srs_error_wrap(err, "make iv");
        }
        init_mp4->config_cipher(kid_, iv_, 16);

        // Each segment opened from now on encrypts its video by this sequence header, and so
        // does the open one, which encrypts its samples when it is reaped.
        if (has_video && format->vcodec_) {
            cipher_vcodec_ = format->vcodec_->id_;
            cipher_nalu_length_size_ = format->vcodec_->NAL_unit_length_ + 1;
            if (current_) {
                current_->config_video_cipher(cipher_vcodec_, cipher_nalu_length_size_);
            }
        }
    }

    if (has_video && has_audio) {
        if ((err = init_mp4->write(format, video_track_id_, audio_track_id_)) != srs_success) {
            return srs_error_wrap(err, "write hls init.mp4 with audio and video");
        }
    } else if (has_video) {
        if ((err = init_mp4->write_video_only(format, video_track_id_)) != srs_success) {
            return srs_error_wrap(err, "write hls init.mp4 with video only");
        }
    } else if (has_audio) {
        if ((err = init_mp4->write_audio_only(format, audio_track_id_)) != srs_success) {
            return srs_error_wrap(err, "write hls init.mp4 with audio only");
        }
    } else {
        return srs_error_new(ERROR_HLS_WRITE_FAILED, "no video and no audio sequence header");
    }

    if ((err = init_mp4->rename()) != srs_success) {
        return srs_error_wrap(err, "rename hls init.mp4");
    }
    init_mp4_file_ = init_mp4->fullpath();

    // the ts url, relative or absolute url.
    // TODO: FIXME: Use url and path manager.
    std::string mp4_path = init_mp4->fullpath();
    if (srs_strings_starts_with(mp4_path, m3u8_dir_)) {
        mp4_path = mp4_path.substr(m3u8_dir_.length());
    }
    while (srs_strings_starts_with(mp4_path, "/")) {
        mp4_path = mp4_path.substr(1);
    }

    string init_mp4_uri = entry_prefix_uri() + mp4_path;

    // The playlist lists the init file after hls_entry_prefix, by its path from the playlist's
    // dir, for the default [app]/[stream]/init.mp4 is in a dir per stream.
    init_mp4_uri_ = playlist_uri(init_mp4->fullpath());

    // use async to call the http hooks, for it will cause thread switch.
    if ((err = async_->execute(new SrsDvrAsyncCallOnHls(_srs_context->get_id(), req_, init_mp4->fullpath(),
                                                        init_mp4_uri, m3u8_, m3u8_url_, 0, 0))) != srs_success) {
        return srs_error_wrap(err, "segment close");
    }

    // use async to call the http hooks, for it will cause thread switch.
    if ((err = async_->execute(new SrsDvrAsyncCallOnHlsNotify(_srs_context->get_id(), req_, init_mp4_uri))) != srs_success) {
        return srs_error_wrap(err, "segment close");
    }

    init_mp4_ready_ = true;
    return err;
}

srs_error_t SrsHlsFmp4Muxer::write_audio(SrsMediaPacket *shared_audio, SrsFormat *format)
{
    srs_error_t err = srs_success;

    if (!current_) {
        if ((err = segment_open(shared_audio->timestamp_ * SRS_UTIME_MILLISECONDS)) != srs_success) {
            return srs_error_wrap(err, "open segment");
        }
    }

    // First, update the duration of the segment, as we might reap the segment. The duration should
    // cover from the first frame to the last frame.
    current_->append(shared_audio->timestamp_);

    // For pure audio, we use a larger threshold to reap segment.
    bool pure_audio_stream = (latest_vcodec_ == SrsVideoCodecIdForbidden || latest_vcodec_ == SrsVideoCodecIdDisabled);

    bool reap = false;
    if (pure_audio_stream) {
        reap = is_segment_absolutely_overflow();
    }

    if (reap) {
        if ((err = segment_close(shared_audio->timestamp_)) != srs_success) {
            return srs_error_wrap(err, "segment close");
        }

        if ((err = segment_open(shared_audio->timestamp_ * SRS_UTIME_MILLISECONDS)) != srs_success) {
            return srs_error_wrap(err, "open segment");
        }
    }

    current_->write(shared_audio, format);
    return err;
}

srs_error_t SrsHlsFmp4Muxer::write_video(SrsMediaPacket *shared_video, SrsFormat *format)
{
    srs_error_t err = srs_success;

    if (!current_) {
        if ((err = segment_open(shared_video->timestamp_ * SRS_UTIME_MILLISECONDS)) != srs_success) {
            return srs_error_wrap(err, "open segment");
        }
    }

    // First, update the duration of the segment, as we might reap the segment. The duration should
    // cover from the first frame to the last frame.
    current_->append(shared_video->timestamp_);

    bool reopen = false;
    if (is_segment_overflow()) {
        // wait for keyframe to reap segment.
        if (!wait_keyframe() || format->video_->frame_type_ == SrsVideoAvcFrameTypeKeyFrame) {
            reopen = true;
        }
    }

    if (reopen) {
        if ((err = segment_close(shared_video->timestamp_)) != srs_success) {
            return srs_error_wrap(err, "segment close");
        }

        if ((err = segment_open(shared_video->timestamp_ * SRS_UTIME_MILLISECONDS)) != srs_success) {
            return srs_error_wrap(err, "open segment");
        }
    }

    current_->write(shared_video, format);

    return err;
}

srs_error_t SrsHlsFmp4Muxer::on_unpublish()
{
    async_->stop();
    return srs_success;
}

srs_error_t SrsHlsFmp4Muxer::update_config(ISrsRequest *r)
{
    srs_error_t err = srs_success;

    srs_freep(req_);
    req_ = r->copy();

    std::string vhost = req_->vhost_;
    std::string stream = req_->stream_;
    std::string app = req_->app_;

    hls_fragment_ = config_->get_hls_fragment(vhost);
    double hls_td_ratio = config_->get_hls_td_ratio(vhost);
    hls_window_ = config_->get_hls_window(vhost);

    // get the hls m3u8 ts list entry prefix config
    hls_entry_prefix_ = config_->get_hls_entry_prefix(vhost);
    // get the hls path config
    hls_path_ = config_->get_hls_path(vhost);
    m3u8_url_ = config_->get_hls_m3u8_file(vhost);
    hls_m4s_file_ = config_->get_hls_fmp4_file(vhost);
    hls_cleanup_ = config_->get_hls_cleanup(vhost);
    hls_wait_keyframe_ = config_->get_hls_wait_keyframe(vhost);
    // the audio overflow, for pure audio to reap segment.
    hls_aof_ratio_ = config_->get_hls_aof_ratio(vhost);
    // whether use floor(timestamp/hls_fragment) for variable timestamp
    hls_ts_floor_ = config_->get_hls_ts_floor(vhost);

    hls_keys_ = config_->get_hls_keys(vhost);
    hls_fragments_per_key_ = config_->get_hls_fragments_per_key(vhost);
    hls_key_file_ = config_->get_hls_key_file(vhost);
    hls_key_file_path_ = config_->get_hls_key_file_path(vhost);
    hls_key_url_ = config_->get_hls_key_url(vhost);

    previous_floor_ts_ = 0;
    accept_floor_ts_ = 0;
    deviation_ts_ = 0;

    // generate the m3u8 dir and path.
    m3u8_url_ = srs_path_build_stream(m3u8_url_, vhost, app, stream);
    m3u8_ = hls_path_ + "/" + m3u8_url_;

    // when update config, reset the history target duration.
    max_td_ = hls_fragment_ * hls_td_ratio;

    // create m3u8 dir once.
    if ((err = create_directories()) != srs_success) {
        return srs_error_wrap(err, "create dir");
    }

    // One writer for every publish, as a segment left open by a failed close at the unpublish
    // still writes with it.
    if (!writer_) {
        writer_ = app_factory_->create_file_writer();
    }

    return err;
}

// LCOV_EXCL_START
srs_error_t SrsHlsFmp4Muxer::create_directories()
{
    srs_error_t err = srs_success;

    SrsPath path;
    m3u8_dir_ = path.filepath_dir(m3u8_);
    if ((err = path.mkdir_all(m3u8_dir_)) != srs_success) {
        return srs_error_wrap(err, "create dir");
    }

    if (hls_keys_ && (hls_path_ != hls_key_file_path_)) {
        string key_file = srs_path_build_stream(hls_key_file_, req_->vhost_, req_->app_, req_->stream_);
        string key_url = hls_key_file_path_ + "/" + key_file;
        string key_dir = path.filepath_dir(key_url);
        if ((err = path.mkdir_all(key_dir)) != srs_success) {
            return srs_error_wrap(err, "create dir");
        }
    }

    return err;
}
// LCOV_EXCL_STOP

srs_error_t SrsHlsFmp4Muxer::segment_open(srs_utime_t basetime)
{
    srs_error_t err = srs_success;

    if (current_) {
        srs_warn("ignore the segment open, for segment is already open.");
        return err;
    }

    // new segment.
    current_ = app_factory_->create_hls_m4s_segment(writer_);
    current_->sequence_no_ = sequence_no_++;

    // A segment that fails to open has no file to write, so it's dropped, and the next frame
    // opens a new one.
    if ((err = write_hls_key()) != srs_success) {
        srs_freep(current_);
        return srs_error_wrap(err, "write hls key");
    }

    // generate filename.
    std::string m4s_file = generate_m4s_filename();

    std::string m4s_path = hls_path_ + "/" + m4s_file;
    current_->set_path(m4s_path);

    // the ts url, relative or absolute url.
    // TODO: FIXME: Use url and path manager.
    std::string m4s_url = current_->fullpath();
    if (srs_strings_starts_with(m4s_url, m3u8_dir_)) {
        m4s_url = m4s_url.substr(m3u8_dir_.length());
    }
    while (srs_strings_starts_with(m4s_url, "/")) {
        m4s_url = m4s_url.substr(1);
    }

    current_->uri_ += entry_prefix_uri() + m4s_url;

    if ((err = current_->initialize(basetime, video_track_id_, audio_track_id_, sequence_no_, m4s_path)) != srs_success) {
        srs_freep(current_);
        return srs_error_wrap(err, "initialize segment");
    }

    if (sequence_header_pending_) {
        current_->set_sequence_header(true);
        sequence_header_pending_ = false;
    }

    return err;
}

std::string SrsHlsFmp4Muxer::generate_m4s_filename()
{

    std::string m4s_file = hls_m4s_file_;

    m4s_file = srs_path_build_stream(m4s_file, req_->vhost_, req_->app_, req_->stream_);

    if (hls_ts_floor_) {
        // accept the floor ts for the first piece.
        int64_t current_floor_ts = srs_time_now_realtime() / hls_fragment_;
        if (!accept_floor_ts_) {
            accept_floor_ts_ = current_floor_ts - 1;
        } else {
            accept_floor_ts_++;
        }

        // jump when deviation more than 10p
        if (accept_floor_ts_ - current_floor_ts > SRS_JUMP_WHEN_PIECE_DEVIATION) {
            srs_warn("hls: jmp for ts deviation, current=%" PRId64 ", accept=%" PRId64, current_floor_ts, accept_floor_ts_);
            accept_floor_ts_ = current_floor_ts - 1;
        }

        // when reap ts, adjust the deviation.
        deviation_ts_ = (int)(accept_floor_ts_ - current_floor_ts);

        // dup/jmp detect for ts in floor mode.
        if (previous_floor_ts_ && previous_floor_ts_ != current_floor_ts - 1) {
            srs_warn("hls: dup/jmp ts, previous=%" PRId64 ", current=%" PRId64 ", accept=%" PRId64 ", deviation=%d",
                     previous_floor_ts_, current_floor_ts, accept_floor_ts_, deviation_ts_);
        }
        previous_floor_ts_ = current_floor_ts;

        // we always ensure the piece is increase one by one.
        std::stringstream ts_floor;
        ts_floor << accept_floor_ts_;
        m4s_file = srs_strings_replace(m4s_file, "[timestamp]", ts_floor.str());

        // TODO: FIMXE: we must use the accept ts floor time to generate the hour variable.
        m4s_file = srs_path_build_timestamp(m4s_file);
    } else {
        m4s_file = srs_path_build_timestamp(m4s_file);
    }

    if (true) {
        std::stringstream ss;
        ss << current_->sequence_no_;
        m4s_file = srs_strings_replace(m4s_file, "[seq]", ss.str());
    }

    return m4s_file;
}

bool SrsHlsFmp4Muxer::is_segment_open()
{
    return current_ != NULL;
}

std::string SrsHlsFmp4Muxer::entry_prefix_uri()
{
    std::string uri = hls_entry_prefix_;
    if (!hls_entry_prefix_.empty() && !srs_strings_ends_with(hls_entry_prefix_, "/")) {
        uri += "/";

        // add the http dir to uri.
        SrsPath path;
        string http_dir = path.filepath_dir(m3u8_url_);
        if (!http_dir.empty()) {
            uri += http_dir + "/";
        }
    }
    return uri;
}

std::string SrsHlsFmp4Muxer::playlist_uri(std::string fullpath)
{
    std::string m3u8_dir = m3u8_dir_ + "/";
    if (srs_strings_starts_with(fullpath, m3u8_dir)) {
        return entry_prefix_uri() + fullpath.substr(m3u8_dir.length());
    }

    SrsPath path;
    return entry_prefix_uri() + path.filepath_base(fullpath);
}

srs_error_t SrsHlsFmp4Muxer::on_sequence_header()
{
    // As with TS, the segment with a sequence header gets a discontinuity in the playlist.
    // A segment opens at the first frame, after the sequence headers of a publish, so the
    // first segment of each publish takes it at its open.
    if (!is_segment_open()) {
        sequence_header_pending_ = true;
        return srs_success;
    }

    current_->set_sequence_header(true);
    return srs_success;
}

bool SrsHlsFmp4Muxer::is_segment_overflow()
{
    // If segment is not open, it cannot overflow.
    if (!is_segment_open()) {
        return false;
    }

    // to prevent very small segment.
    if (current_->duration() < 2 * SRS_HLS_SEGMENT_MIN_DURATION) {
        return false;
    }

    // Use N% deviation, to smoother.
    srs_utime_t deviation = hls_ts_floor_ ? SRS_HLS_FLOOR_REAP_PERCENT * deviation_ts_ * hls_fragment_ : 0;

    // Keep in mind that we use max_td for the base duration, not the hls_fragment. To calculate
    // max_td, multiply hls_fragment by hls_td_ratio.
    return current_->duration() >= max_td_ + deviation;
}

bool SrsHlsFmp4Muxer::wait_keyframe()
{
    return hls_wait_keyframe_;
}

bool SrsHlsFmp4Muxer::is_segment_absolutely_overflow()
{
    // If segment is not open, it cannot overflow.
    if (!is_segment_open()) {
        return false;
    }

    // to prevent very small segment.
    if (current_->duration() < 2 * SRS_HLS_SEGMENT_MIN_DURATION) {
        return false;
    }

    // use N% deviation, to smoother.
    srs_utime_t deviation = hls_ts_floor_ ? SRS_HLS_FLOOR_REAP_PERCENT * deviation_ts_ * hls_fragment_ : 0;
    return current_->duration() >= hls_aof_ratio_ * hls_fragment_ + deviation;
}

void SrsHlsFmp4Muxer::update_duration(uint64_t dts)
{
    // If segment is not open, ignore the update event.
    if (!is_segment_open()) {
        return;
    }
    current_->append(dts / 90);
}

srs_error_t SrsHlsFmp4Muxer::segment_close(uint64_t dts)
{
    srs_error_t err = do_segment_close(dts);

    return err;
}

srs_error_t SrsHlsFmp4Muxer::do_segment_close(uint64_t dts)
{
    srs_error_t err = srs_success;

    if (!current_) {
        srs_warn("ignore the segment close, for segment is not open.");
        return err;
    }

    if ((err = current_->reap(dts)) != srs_success) {

        return srs_error_wrap(err, "reap segment");
    }

    // use async to call the http hooks, for it will cause thread switch.
    if ((err = async_->execute(new SrsDvrAsyncCallOnHls(_srs_context->get_id(), req_, current_->fullpath(),
                                                        current_->uri_, m3u8_, m3u8_url_, current_->sequence_no_, current_->duration()))) != srs_success) {
        return srs_error_wrap(err, "segment close");
    }

    // use async to call the http hooks, for it will cause thread switch.
    if ((err = async_->execute(new SrsDvrAsyncCallOnHlsNotify(_srs_context->get_id(), req_, current_->uri_))) != srs_success) {
        return srs_error_wrap(err, "segment close");
    }

    segments_->append(current_);
    current_ = NULL;

    // shrink the segments.
    segments_->shrink(hls_window_);

    // refresh the m3u8, donot contains the removed ts
    if ((err = refresh_m3u8()) != srs_success) {
        return srs_error_wrap(err, "refresh m3u8");
    }

    // remove the ts file.
    segments_->clear_expired(hls_cleanup_);

    return err;
}

srs_error_t SrsHlsFmp4Muxer::make_iv()
{
    srs_error_t err = srs_success;

    // The init file holds the constant IV of cbcs, which every segment encrypts its samples
    // with, so the IV is made once, before the init file, and kept for each new key.
    if (!iv_ready_) {
        if (RAND_bytes(iv_, 16) != 1) {
            return srs_error_new(ERROR_SYSTEM_FILE_WRITE, "rand iv failed");
        }
        iv_ready_ = true;
    }

    return err;
}

srs_error_t SrsHlsFmp4Muxer::write_hls_key()
{
    srs_error_t err = srs_success;

    if (hls_keys_ && (err = make_iv()) != srs_success) {
        return srs_error_wrap(err, "make iv");
    }

    if (hls_keys_ && current_->sequence_no_ % hls_fragments_per_key_ == 0) {
        if (RAND_bytes(key_, 16) != 1) {
            return srs_error_new(ERROR_SYSTEM_FILE_WRITE, "rand key failed");
        }
        if (RAND_bytes(kid_, 16) != 1) {
            return srs_error_new(ERROR_SYSTEM_FILE_WRITE, "rand kid failed");
        }

        string key_file = srs_path_build_stream(hls_key_file_, req_->vhost_, req_->app_, req_->stream_);
        key_file = srs_strings_replace(key_file, "[seq]", srs_strconv_format_int(current_->sequence_no_));
        string key_url = hls_key_file_path_ + "/" + key_file;

        SrsUniquePtr<ISrsFileWriter> fw(app_factory_->create_file_writer());
        if ((err = fw->open(key_url)) != srs_success) {
            return srs_error_wrap(err, "open file %s", key_url.c_str());
        }

        err = fw->write(key_, 16, NULL);
        fw->close();

        if (err != srs_success) {
            return srs_error_wrap(err, "write key");
        }
    }

    if (hls_keys_) {
        current_->config_cipher(key_, iv_);
        current_->config_video_cipher(cipher_vcodec_, cipher_nalu_length_size_);
    }

    return err;
}

// LCOV_EXCL_START
srs_error_t SrsHlsFmp4Muxer::refresh_m3u8()
{
    srs_error_t err = srs_success;

    // no segments, also no m3u8, return.
    if (segments_->empty()) {
        return err;
    }

    std::string temp_m3u8 = m3u8_ + ".temp";
    if ((err = do_refresh_m3u8(temp_m3u8)) == srs_success) {
        if (rename(temp_m3u8.c_str(), m3u8_.c_str()) < 0) {
            err = srs_error_new(ERROR_HLS_WRITE_FAILED, "hls: rename m3u8 file failed. %s => %s", temp_m3u8.c_str(), m3u8_.c_str());
        }
    }

    // remove the temp file, and keep the error of the write or rename.
    SrsUniquePtr<SrsPath> path(app_factory_->create_path());
    if (path->exists(temp_m3u8)) {
        srs_error_t r0 = path->unlink(temp_m3u8);
        if (r0 != srs_success) {
            srs_warn("refresh: ignore remove m3u8 failed, %s", srs_error_desc(r0).c_str());
            srs_freep(r0);
        }
    }

    return err;
}
// LCOV_EXCL_STOP

srs_error_t SrsHlsFmp4Muxer::do_refresh_m3u8(std::string m3u8_file)
{
    srs_error_t err = srs_success;

    // no segments, return.
    if (segments_->empty()) {
        return err;
    }

    SrsUniquePtr<ISrsFileWriter> writer(app_factory_->create_file_writer());
    if ((err = writer->open(m3u8_file)) != srs_success) {
        return srs_error_wrap(err, "hls: open m3u8 file %s", m3u8_file.c_str());
    }

    // #EXTM3U\n
    // #EXT-X-VERSION:3\n
    std::stringstream ss;
    ss << "#EXTM3U" << SRS_CONSTS_LF;
    // TODO: for fmp4 set #EXT-X-VERSION:7, need support tag #EXT-X-MAP:URI="init.mp4", which
    // at least version:5
    // DOC: https://developer.apple.com/documentation/http-live-streaming/about-the-ext-x-version-tag
    ss << "#EXT-X-VERSION:7" << SRS_CONSTS_LF;

    // #EXT-X-MEDIA-SEQUENCE:4294967295\n
    SrsHlsM4sSegment *first = dynamic_cast<SrsHlsM4sSegment *>(segments_->first());
    if (first == NULL) {
        return srs_error_new(ERROR_HLS_WRITE_FAILED, "segments cast");
    }

    ss << "#EXT-X-MEDIA-SEQUENCE:" << first->sequence_no_ << SRS_CONSTS_LF;

    // #EXT-X-TARGETDURATION:4294967295\n
    /**
     * @see hls-m3u8-draft-pantos-http-live-streaming-12.pdf, page 25
     * The Media Playlist file MUST contain an EXT-X-TARGETDURATION tag.
     * Its value MUST be equal to or greater than the EXTINF duration of any
     * media segment that appears or will appear in the Playlist file,
     * rounded to the nearest integer. Its value MUST NOT change. A
     * typical target duration is 10 seconds.
     */
    srs_utime_t max_duration = segments_->max_duration();
    int target_duration = (int)ceil(srsu2msi(srs_max(max_duration, max_td_)) / 1000.0);

    ss << "#EXT-X-TARGETDURATION:" << target_duration << SRS_CONSTS_LF;

    // TODO: add #EXT-X-MAP:URI="init.mp4" for fmp4
    ss << "#EXT-X-MAP:URI=\"" << init_mp4_uri_ << "\"" << SRS_CONSTS_LF;

    // write all segments
    for (int i = 0; i < segments_->size(); i++) {
        SrsHlsM4sSegment *segment = dynamic_cast<SrsHlsM4sSegment *>(segments_->at(i));
        if ((err = do_refresh_m3u8_segment(segment, ss)) != srs_success) {
            return srs_error_wrap(err, "hls: refresh m3u8 segment");
        }
    }

    // write m3u8 to writer.
    std::string m3u8 = ss.str();
    if ((err = writer->write((char *)m3u8.c_str(), (int)m3u8.length(), NULL)) != srs_success) {
        return srs_error_wrap(err, "hls: write m3u8");
    }

    return err;
}

srs_error_t SrsHlsFmp4Muxer::do_refresh_m3u8_segment(SrsHlsM4sSegment *segment, std::stringstream &ss)
{
    srs_error_t err = srs_success;

    if (segment->is_sequence_header()) {
        // #EXT-X-DISCONTINUITY\n
        ss << "#EXT-X-DISCONTINUITY" << SRS_CONSTS_LF;
    }

    if (hls_keys_ && segment->encrypted_ && ((segment->sequence_no_ % hls_fragments_per_key_) == 0)) {
        char hexiv[33];
        srs_hex_encode_to_string(hexiv, segment->iv_, 16);
        hexiv[32] = '\0';

        string key_file = srs_path_build_stream(hls_key_file_, req_->vhost_, req_->app_, req_->stream_);
        key_file = srs_strings_replace(key_file, "[seq]", srs_strconv_format_int(segment->sequence_no_));

        string key_path = srs_hls_build_key_uri(hls_key_url_, hls_key_file_path_, key_file, m3u8_dir_);

        ss << "#EXT-X-KEY:METHOD=SAMPLE-AES,URI=" << "\"" << key_path << "\",IV=0x" << hexiv << SRS_CONSTS_LF;
    }

    // "#EXTINF:4294967295.208,\n"
    ss.precision(3);
    ss.setf(std::ios::fixed, std::ios::floatfield);
    ss << "#EXTINF:" << srsu2msi(segment->duration()) / 1000.0 << ", no desc" << SRS_CONSTS_LF;

    // {file name}\n
    std::string seg_uri = segment->fullpath();
    if (true) {
        std::stringstream stemp;
        stemp << srsu2msi(segment->duration());
        seg_uri = srs_strings_replace(seg_uri, "[duration]", stemp.str());
    }
    ss << playlist_uri(seg_uri) << SRS_CONSTS_LF;

    return err;
}

ISrsHlsMuxer::ISrsHlsMuxer()
{
}

ISrsHlsMuxer::~ISrsHlsMuxer()
{
}

SrsHlsMuxer::SrsHlsMuxer()
{
    req_ = NULL;
    hls_fragment_ = hls_window_ = 0;
    hls_aof_ratio_ = 1.0;
    deviation_ts_ = 0;
    hls_cleanup_ = true;
    hls_wait_keyframe_ = true;
    previous_floor_ts_ = 0;
    accept_floor_ts_ = 0;
    hls_ts_floor_ = false;
    max_td_ = 0;
    writer_ = NULL;
    sequence_no_ = 0;
    current_ = NULL;
    hls_keys_ = false;
    hls_fragments_per_key_ = 0;
    async_ = new SrsAsyncCallWorker();
    context_ = new SrsTsContext();
    segments_ = new SrsFragmentWindow();
    latest_acodec_ = SrsAudioCodecIdForbidden;
    latest_vcodec_ = SrsVideoCodecIdForbidden;
    current_written_ = false;
    video_written_in_publish_ = false;
    written_audio_start_ms_ = -1;
    written_audio_end_ms_ = -1;
    last_segment_audio_only_ = false;
    published_in_publish_ = false;

    memset(key_, 0, 16);
    memset(iv_, 0, 16);

    config_ = _srs_config;
    app_factory_ = _srs_app_factory;
}

SrsHlsMuxer::~SrsHlsMuxer()
{
    srs_freep(segments_);
    srs_freep(current_);
    srs_freep(req_);
    srs_freep(async_);
    srs_freep(context_);
    srs_freep(writer_);

    config_ = NULL;
    app_factory_ = NULL;
}

// LCOV_EXCL_START
void SrsHlsMuxer::dispose()
{
    srs_error_t err = srs_success;

    segments_->dispose();

    if (current_) {
        if ((err = current_->unlink_tmpfile()) != srs_success) {
            srs_warn("Unlink tmp ts failed %s", srs_error_desc(err).c_str());
            srs_freep(err);
        }
        srs_freep(current_);
    }

    SrsUniquePtr<SrsPath> path(app_factory_->create_path());
    if (path->exists(m3u8_)) {
        if ((err = path->unlink(m3u8_)) != srs_success) {
            srs_warn("dispose: ignore remove m3u8 failed, %s", srs_error_desc(err).c_str());
            srs_freep(err);
        }
    }

    srs_trace("gracefully dispose hls %s", req_ ? req_->get_stream_url().c_str() : "");
}
// LCOV_EXCL_STOP

int SrsHlsMuxer::sequence_no()
{
    return sequence_no_;
}

string SrsHlsMuxer::ts_url()
{
    return current_ ? current_->uri_ : "";
}

srs_utime_t SrsHlsMuxer::duration()
{
    return current_ ? current_->duration() : 0;
}

int SrsHlsMuxer::deviation()
{
    // no floor, no deviation.
    if (!hls_ts_floor_) {
        return 0;
    }

    return deviation_ts_;
}

SrsAudioCodecId SrsHlsMuxer::latest_acodec()
{
    // If current context writer exists, we query from it.
    if (current_ && current_->tscw_)
        return current_->tscw_->acodec();

    // Get the configured or updated config.
    return latest_acodec_;
}

void SrsHlsMuxer::set_latest_acodec(SrsAudioCodecId v)
{
    // Refresh the codec in context writer for current segment.
    if (current_ && current_->tscw_)
        current_->tscw_->set_acodec(v);

    // Refresh the codec for future segments.
    latest_acodec_ = v;
}

SrsVideoCodecId SrsHlsMuxer::latest_vcodec()
{
    // If current context writer exists, we query from it.
    if (current_ && current_->tscw_)
        return current_->tscw_->vcodec();

    // Get the configured or updated config.
    return latest_vcodec_;
}

void SrsHlsMuxer::set_latest_vcodec(SrsVideoCodecId v)
{
    // Refresh the codec in context writer for current segment.
    if (current_ && current_->tscw_)
        current_->tscw_->set_vcodec(v);

    // Refresh the codec for future segments.
    latest_vcodec_ = v;
}

srs_error_t SrsHlsMuxer::update_video_codec(SrsVideoCodecId vcodec)
{
    srs_error_t err = srs_success;

    if (latest_vcodec() == vcodec) {
        return err;
    }

    // No TS packet has been written yet, so the current segment will emit its initial PMT with the codec we just
    // learned from the first video media frame. If the previous published entry was audio-only, this entry starts a
    // new track set, which needs a discontinuity even though nothing was written into it before this frame.
    if (!current_ || !current_written_) {
        if (current_ && last_segment_audio_only_) {
            current_->discontinuity_ = true;
            current_->startup_video_ = true;
        }
        set_latest_vcodec(vcodec);
        return err;
    }

    // Once real video media has been written in this publish, the segment is established. A later codec change keeps
    // that media and uses the regular PMT refresh.
    if (video_written_in_publish_) {
        set_latest_vcodec(vcodec);
        return err;
    }

    // The current segment holds only audio written before the first video media frame, so its initial PMT already
    // advertises audio only. Finalize it as its own audio-only entry and start the video codec in the next segment, so
    // the first video-bearing segment's first PMT advertises the real codec.
    //
    // The duration of the audio-only entry is the exact span of the audio actually written into it, measured to the
    // end of the last AAC frame. Its aggregate start DTS understates the media, and the first video timestamp is later
    // than the audio, so neither may be used. Cached audio whose timestamp was already seen but whose media was not
    // written yet may have extended the duration, so set it to the written span relative to the segment start. If no
    // measured span is available, keep the media in this segment and let the regular PMT refresh advertise the codec
    // rather than publish a zero or understated entry.
    int64_t written_span_ms = 0;
    if (written_audio_start_ms_ >= 0 && written_audio_end_ms_ > written_audio_start_ms_) {
        written_span_ms = written_audio_end_ms_ - written_audio_start_ms_;
    }
    if (written_span_ms > 0) {
        int64_t start_ms = (int64_t)(current_->get_start_dts() / SRS_UTIME_MILLISECONDS);
        current_->append(start_ms + written_span_ms);
    }
    if (current_->duration() <= 0) {
        srs_warn("hls: keep unmeasured audio segment for video codec %d(%s)",
                 vcodec, srs_video_codec_id2str(vcodec).c_str());
        set_latest_vcodec(vcodec);
        return err;
    }

    srs_trace("hls: close audio-only segment for video codec %d(%s), duration=%dms",
              vcodec, srs_video_codec_id2str(vcodec).c_str(), srsu2msi(current_->duration()));

    if ((err = segment_close(true)) != srs_success) {
        // A close failure still frees the segment. Reopen one for the next packet to write, as the normal reap does;
        // the codec is applied again at the next video media frame because it is not set on this path.
        srs_error_t r0 = segment_open();
        if (r0 != srs_success) {
            srs_warn("close segment err %s", srs_error_desc(r0).c_str());
            srs_freep(r0);
        }

        return srs_error_wrap(err, "hls: close audio-only segment");
    }

    set_latest_vcodec(vcodec);

    if ((err = segment_open()) != srs_success) {
        return srs_error_wrap(err, "hls: open segment for video codec");
    }

    // The audio-only entry was just published and this entry starts a new track set, so it needs a discontinuity.
    current_->discontinuity_ = true;
    current_->startup_video_ = true;

    return err;
}

void SrsHlsMuxer::mark_startup_video()
{
    // The merged first entry carries the startup AAC and the first video frame. Mark it like the
    // first video-bearing segment after an audio-only entry, so its measured AAC span and the
    // short-segment keep rule protect the entry when the first video DTS is below the minimum.
    if (current_) {
        current_->startup_video_ = true;
    }
}

// CRITICAL: This method is called AFTER the source has been added to the source pool
// in the fetch_or_create pattern (see PR 4449).
//
// IMPORTANT: All field initialization in this method MUST NOT cause coroutine context switches.
// This prevents the race condition where multiple coroutines could create duplicate sources
// for the same stream when context switches occurred during initialization.
srs_error_t SrsHlsMuxer::initialize()
{
    return srs_success;
}

srs_error_t SrsHlsMuxer::on_publish(ISrsRequest *req, bool external_publish)
{
    srs_error_t err = srs_success;

    // Codec knowledge of a publication must not leak into the next one: a republish whose first segment is video-only
    // would otherwise advertise the previous audio codec and add an audio PID it never writes, and a republish whose
    // first segment is audio-only would advertise the previous video codec with PCR on a video PID it never writes.
    // The controller releases the old publication's cached and retained audio before the new publish, and the first
    // frame of each track refreshes its codec before that frame is written.
    latest_acodec_ = SrsAudioCodecIdForbidden;
    latest_vcodec_ = SrsVideoCodecIdForbidden;
    current_written_ = false;
    video_written_in_publish_ = false;
    written_audio_start_ms_ = -1;
    written_audio_end_ms_ = -1;
    // A reload or resume restarts the muxer for the same publisher. It must not forget that this
    // publish already listed a first segment, or a later sequence header would arm protection
    // retroactively against an entry that was already published.
    if (external_publish) {
        published_in_publish_ = false;
    }

    if ((err = async_->start()) != srs_success) {
        return srs_error_wrap(err, "async start");
    }

    return err;
}

srs_error_t SrsHlsMuxer::on_unpublish()
{
    async_->stop();
    return srs_success;
}

srs_error_t SrsHlsMuxer::update_config(ISrsRequest *r, string entry_prefix,
                                       string path, string m3u8_file, string ts_file, srs_utime_t fragment, srs_utime_t window,
                                       bool ts_floor, double aof_ratio, bool cleanup, bool wait_keyframe, bool keys,
                                       int fragments_per_key, string key_file, string key_file_path, string key_url)
{
    srs_error_t err = srs_success;

    srs_freep(req_);
    req_ = r->copy();

    hls_entry_prefix_ = entry_prefix;
    hls_path_ = path;
    hls_ts_file_ = ts_file;
    hls_fragment_ = fragment;
    hls_aof_ratio_ = aof_ratio;
    hls_ts_floor_ = ts_floor;
    hls_cleanup_ = cleanup;
    hls_wait_keyframe_ = wait_keyframe;
    previous_floor_ts_ = 0;
    accept_floor_ts_ = 0;
    hls_window_ = window;
    deviation_ts_ = 0;

    hls_keys_ = keys;
    hls_fragments_per_key_ = fragments_per_key;
    hls_key_file_ = key_file;
    hls_key_file_path_ = key_file_path;
    hls_key_url_ = key_url;

    // generate the m3u8 dir and path.
    m3u8_url_ = srs_path_build_stream(m3u8_file, req_->vhost_, req_->app_, req_->stream_);
    m3u8_ = path + "/" + m3u8_url_;

    // when update config, reset the history target duration.
    max_td_ = fragment * config_->get_hls_td_ratio(r->vhost_);

    if ((err = create_directories()) != srs_success) {
        return srs_error_wrap(err, "create dir");
    }

    // A segment the last publish left open holds the writer freed below, so drop it and its temp
    // file. It is left open when the unpublish failed to write it, or when the publish failed to
    // write its key; its last data may be incomplete, so it is not listed.
    if (current_) {
        if ((err = current_->unlink_tmpfile()) != srs_success) {
            srs_warn("ignore unlink tmp ts failed %s", srs_error_desc(err).c_str());
            srs_freep(err);
        }
        srs_freep(current_);
    }

    // The last publish's writer, which no segment uses now: a segment in the window writes no
    // more.
    srs_freep(writer_);
    if (hls_keys_) {
        writer_ = app_factory_->create_enc_file_writer();
    } else {
        writer_ = app_factory_->create_file_writer();
    }

    return err;
}

// LCOV_EXCL_START
srs_error_t SrsHlsMuxer::create_directories()
{
    srs_error_t err = srs_success;

    // create m3u8 dir once.
    SrsPath path_util;
    m3u8_dir_ = path_util.filepath_dir(m3u8_);
    if ((err = path_util.mkdir_all(m3u8_dir_)) != srs_success) {
        return srs_error_wrap(err, "create dir");
    }

    if (hls_keys_ && (hls_path_ != hls_key_file_path_)) {
        string key_file = srs_path_build_stream(hls_key_file_, req_->vhost_, req_->app_, req_->stream_);
        string key_url = hls_key_file_path_ + "/" + key_file;
        string key_dir = path_util.filepath_dir(key_url);
        if ((err = path_util.mkdir_all(key_dir)) != srs_success) {
            return srs_error_wrap(err, "create dir");
        }
    }

    return err;
}
// LCOV_EXCL_STOP

srs_error_t SrsHlsMuxer::recover_hls()
{
    srs_error_t err = srs_success;

    // exist the m3u8 file.
    SrsUniquePtr<SrsPath> path(app_factory_->create_path());
    if (!path->exists(m3u8_)) {
        return err;
    }

    return do_recover_hls();
}

srs_error_t SrsHlsMuxer::do_recover_hls()
{
    srs_error_t err = srs_success;

    srs_trace("hls: recover stream m3u8=%s, m3u8_url=%s, hls_path=%s",
              m3u8_.c_str(), m3u8_url_.c_str(), hls_path_.c_str());

    // read whole m3u8 file content as a string
    SrsUniquePtr<ISrsFileReader> fr(app_factory_->create_file_reader());
    if ((err = fr->open(m3u8_)) != srs_success) {
        return srs_error_wrap(err, "open file");
    }

    std::string body;
    if ((err = srs_io_readall(fr.get(), body)) != srs_success) {
        return srs_error_wrap(err, "read data");
    }
    // An empty m3u8, such as one left by a power loss right after its rename, has nothing to recover, so start a new
    // one as if there were none.
    if (body.empty()) {
        srs_warn("hls: ignore empty m3u8=%s", m3u8_.c_str());
        return err;
    }

    bool discon = false;
    bool encrypted = false;
    unsigned char iv[16];
    memset(iv, 0, 16);

    std::string ptl;
    while (!body.empty()) {
        size_t pos = string::npos;

        std::string line;
        if ((pos = body.find("\n")) != string::npos) {
            line = body.substr(0, pos);
            body = body.substr(pos + 1);
        } else {
            line = body;
            body = "";
        }

        line = srs_strings_replace(line, "\r", "");
        line = srs_strings_replace(line, " ", "");

        // #EXT-X-VERSION:3
        // the version must be 3.0
        if (srs_strings_starts_with(line, "#EXT-X-VERSION:")) {
            if (!srs_strings_ends_with(line, ":3")) {
                srs_warn("m3u8 3.0 required, actual is %s", line.c_str());
            }
            continue;
        }

        // #EXT-X-PLAYLIST-TYPE:VOD
        // the playlist type, vod or nothing.
        if (srs_strings_starts_with(line, "#EXT-X-PLAYLIST-TYPE:")) {
            ptl = line;
            continue;
        }

        // #EXT-X-MEDIA-SEQUENCE:4294967295
        // the media sequence no.
        if (srs_strings_starts_with(line, "#EXT-X-MEDIA-SEQUENCE:")) {
            sequence_no_ = ::atof(line.substr(string("#EXT-X-MEDIA-SEQUENCE:").length()).c_str());
        }

        // #EXT-X-DISCONTINUITY
        // the discontinuity tag.
        if (srs_strings_starts_with(line, "#EXT-X-DISCONTINUITY")) {
            discon = true;
        }

        // #EXT-X-KEY:METHOD=AES-128,URI="livestream-5.key",IV=0x0102030405060708090A0B0C0D0E0F10
        // the IV the next segment is encrypted with, which the m3u8 refresh writes again. Without it, the refresh
        // writes no key for the segment rather than a wrong IV.
        if (srs_strings_starts_with(line, "#EXT-X-KEY:")) {
            std::string hexiv;
            if ((pos = line.find(",IV=0x")) != string::npos) {
                hexiv = line.substr(pos + 6);
            }
            encrypted = hexiv.length() == 32 && srs_hex_decode_string(iv, hexiv.c_str(), 32) == 16;
            continue;
        }

        // #EXTINF:11.401,
        // livestream-5.ts
        // parse each ts entry, expect current line is inf.
        if (!srs_strings_starts_with(line, "#EXTINF:")) {
            continue;
        }

        // expect next line is url.
        std::string ts_url;
        if ((pos = body.find("\n")) != string::npos) {
            ts_url = body.substr(0, pos);
            body = body.substr(pos + 1);
        } else {
            srs_warn("ts entry unexpected eof, inf=%s", line.c_str());
            break;
        }

        // parse the ts duration.
        line = line.substr(string("#EXTINF:").length());
        if ((pos = line.find(",")) != string::npos) {
            line = line.substr(0, pos);
        }

        double ts_duration = ::atof(line.c_str());

        // Only create new segment if it doesn't already exist
        if (!segment_exists(ts_url)) {
            // load the default acodec, use the same logic as segment_open().
            SrsAudioCodecId default_acodec = SrsAudioCodecIdDisabled;

            // Now that we know the latest audio codec in stream, use it.
            if (latest_acodec_ != SrsAudioCodecIdForbidden)
                default_acodec = latest_acodec_;

            // load the default vcodec, use the same logic as segment_open().
            SrsVideoCodecId default_vcodec = SrsVideoCodecIdDisabled;

            // Now that we know the latest video codec in stream, use it.
            if (latest_vcodec_ != SrsVideoCodecIdForbidden)
                default_vcodec = latest_vcodec_;

            // new segment.
            SrsHlsSegment *seg = new SrsHlsSegment(context_, default_acodec, default_vcodec, writer_);
            seg->sequence_no_ = sequence_no_++;
            seg->set_path(hls_path_ + "/" + req_->app_ + "/" + ts_url);
            seg->uri_ = ts_url;
            seg->set_sequence_header(discon);
            if (encrypted) {
                memcpy(seg->iv_, iv, 16);
                seg->encrypted_ = true;
            }

            seg->append(0);
            seg->append(ts_duration * 1000);

            segments_->append(seg);
        } else {
            // Segment already exists, just increment sequence number to maintain consistency
            sequence_no_++;
        }

        discon = false;
        encrypted = false;
    }

    return err;
}

bool SrsHlsMuxer::segment_exists(const std::string &ts_url)
{
    for (int i = 0; i < segments_->size(); i++) {
        SrsHlsSegment *existing_seg = dynamic_cast<SrsHlsSegment *>(segments_->at(i));
        if (existing_seg && existing_seg->uri_ == ts_url) {
            return true;
        }
    }
    return false;
}

srs_error_t SrsHlsMuxer::segment_open()
{
    srs_error_t err = srs_success;

    if (current_) {
        srs_warn("ignore the segment open, for segment is already open.");
        return err;
    }

    // when segment open, the current segment must be NULL.
    srs_assert(!current_);

    // load the default acodec from config.
    SrsAudioCodecId default_acodec = SrsAudioCodecIdDisabled;

    // Now that we know the latest audio codec in stream, use it.
    if (latest_acodec_ != SrsAudioCodecIdForbidden)
        default_acodec = latest_acodec_;

    // load the default vcodec from config.
    SrsVideoCodecId default_vcodec = SrsVideoCodecIdDisabled;

    // Now that we know the latest video codec in stream, use it.
    if (latest_vcodec_ != SrsVideoCodecIdForbidden)
        default_vcodec = latest_vcodec_;

    // new segment.
    current_ = new SrsHlsSegment(context_, default_acodec, default_vcodec, writer_);
    current_->sequence_no_ = sequence_no_++;

    if ((err = write_hls_key()) != srs_success) {
        return srs_error_wrap(err, "write hls key");
    }

    // generate filename.
    std::string ts_file = generate_ts_filename();
    current_->set_path(hls_path_ + "/" + ts_file);

    // the ts url, relative or absolute url.
    // TODO: FIXME: Use url and path manager.
    std::string ts_url = current_->fullpath();
    if (srs_strings_starts_with(ts_url, m3u8_dir_)) {
        ts_url = ts_url.substr(m3u8_dir_.length());
    }
    while (srs_strings_starts_with(ts_url, "/")) {
        ts_url = ts_url.substr(1);
    }
    current_->uri_ += hls_entry_prefix_;
    if (!hls_entry_prefix_.empty() && !srs_strings_ends_with(hls_entry_prefix_, "/")) {
        current_->uri_ += "/";

        // add the http dir to uri.
        SrsPath path;
        string http_dir = path.filepath_dir(m3u8_url_);
        if (!http_dir.empty()) {
            current_->uri_ += http_dir + "/";
        }
    }
    current_->uri_ += ts_url;

    // create dir recursively for hls.
    if ((err = current_->create_dir()) != srs_success) {
        return srs_error_wrap(err, "create dir");
    }

    // open temp ts file.
    std::string tmp_file = current_->tmppath();
    if ((err = current_->writer_->open(tmp_file)) != srs_success) {
        return srs_error_wrap(err, "open hls muxer");
    }

    // reset the context for a new ts start.
    context_->reset();

    current_written_ = false;
    written_audio_start_ms_ = -1;
    written_audio_end_ms_ = -1;

    return err;
}

string SrsHlsMuxer::generate_ts_filename()
{
    std::string ts_file = hls_ts_file_;

    ts_file = srs_path_build_stream(ts_file, req_->vhost_, req_->app_, req_->stream_);

    if (hls_ts_floor_) {
        // accept the floor ts for the first piece.
        int64_t current_floor_ts = srs_time_now_realtime() / hls_fragment_;
        if (!accept_floor_ts_) {
            accept_floor_ts_ = current_floor_ts - 1;
        } else {
            accept_floor_ts_++;
        }

        // jump when deviation more than 10p
        if (accept_floor_ts_ - current_floor_ts > SRS_JUMP_WHEN_PIECE_DEVIATION) {
            srs_warn("hls: jmp for ts deviation, current=%" PRId64 ", accept=%" PRId64, current_floor_ts, accept_floor_ts_);
            accept_floor_ts_ = current_floor_ts - 1;
        }

        // when reap ts, adjust the deviation.
        deviation_ts_ = (int)(accept_floor_ts_ - current_floor_ts);

        // dup/jmp detect for ts in floor mode.
        if (previous_floor_ts_ && previous_floor_ts_ != current_floor_ts - 1) {
            srs_warn("hls: dup/jmp ts, previous=%" PRId64 ", current=%" PRId64 ", accept=%" PRId64 ", deviation=%d",
                     previous_floor_ts_, current_floor_ts, accept_floor_ts_, deviation_ts_);
        }
        previous_floor_ts_ = current_floor_ts;

        // we always ensure the piece is increase one by one.
        std::stringstream ts_floor;
        ts_floor << accept_floor_ts_;
        ts_file = srs_strings_replace(ts_file, "[timestamp]", ts_floor.str());

        // TODO: FIMXE: we must use the accept ts floor time to generate the hour variable.
        ts_file = srs_path_build_timestamp(ts_file);
    } else {
        ts_file = srs_path_build_timestamp(ts_file);
    }

    if (true) {
        std::stringstream ss;
        ss << current_->sequence_no_;
        ts_file = srs_strings_replace(ts_file, "[seq]", ss.str());
    }

    return ts_file;
}

srs_error_t SrsHlsMuxer::on_sequence_header()
{
    srs_error_t err = srs_success;

    // If segment is not open, ignore the sequence header event.
    if (!is_segment_open()) {
        srs_warn("sequence header ignored, for segment is not open.");
        return err;
    }

    // set the current segment to sequence header,
    // when close the segement, it will write a discontinuity to m3u8 file.
    current_->set_sequence_header(true);

    return err;
}

bool SrsHlsMuxer::is_segment_open()
{
    return current_ != NULL;
}

bool SrsHlsMuxer::is_segment_overflow()
{
    // If segment is not open, it cannot overflow.
    if (!is_segment_open()) {
        return false;
    }

    // to prevent very small segment.
    if (current_->duration() < 2 * SRS_HLS_SEGMENT_MIN_DURATION) {
        return false;
    }

    // Use N% deviation, to smoother.
    srs_utime_t deviation = hls_ts_floor_ ? SRS_HLS_FLOOR_REAP_PERCENT * deviation_ts_ * hls_fragment_ : 0;

    // Keep in mind that we use max_td for the base duration, not the hls_fragment. To calculate
    // max_td, multiply hls_fragment by hls_td_ratio.
    return current_->duration() >= max_td_ + deviation;
}

bool SrsHlsMuxer::wait_keyframe()
{
    return hls_wait_keyframe_;
}

bool SrsHlsMuxer::is_segment_absolutely_overflow()
{
    // If segment is not open, it cannot overflow.
    if (!is_segment_open()) {
        return false;
    }

    // to prevent very small segment.
    if (current_->duration() < 2 * SRS_HLS_SEGMENT_MIN_DURATION) {
        return false;
    }

    // use N% deviation, to smoother.
    srs_utime_t deviation = hls_ts_floor_ ? SRS_HLS_FLOOR_REAP_PERCENT * deviation_ts_ * hls_fragment_ : 0;
    return current_->duration() >= hls_aof_ratio_ * hls_fragment_ + deviation;
}

bool SrsHlsMuxer::has_published_segment()
{
    return published_in_publish_;
}

bool SrsHlsMuxer::has_written_video()
{
    return video_written_in_publish_;
}

bool SrsHlsMuxer::discard_unlisted_audio()
{
    // Only an unlisted segment holding written audio but no video is the pure-audio first entry the
    // startup protection must prevent. Nothing else is touched, and published entries are kept.
    if (!current_ || !current_written_ || video_written_in_publish_) {
        return false;
    }

    srs_trace("hls: discard unlisted audio segment %s at startup video protection", current_->uri_.c_str());

    if (!discard_segment()) {
        return false;
    }

    // Keep a segment open for the next media, as the normal reap does. If it cannot open, the next
    // write is ignored and the protection still owns the retained audio, so nothing is published.
    srs_error_t err = segment_open();
    if (err != srs_success) {
        srs_warn("hls: reopen segment after discarding unlisted audio failed, %s", srs_error_desc(err).c_str());
        srs_freep(err);
    }

    return true;
}

bool SrsHlsMuxer::pure_audio()
{
    return current_ && current_->tscw_ && current_->tscw_->vcodec() == SrsVideoCodecIdDisabled;
}

srs_error_t SrsHlsMuxer::flush_audio(SrsTsMessageCache *cache)
{
    srs_error_t err = srs_success;

    // if current is NULL, segment is not open, ignore the flush event.
    if (!current_) {
        srs_warn("flush audio ignored, for segment is not open.");
        return err;
    }

    if (!cache->audio_ || cache->audio_->payload_->length() <= 0) {
        return err;
    }

    // update the duration of segment.
    update_duration(cache->audio_->dts_);

    if ((err = current_->tscw_->write_audio(cache->audio_)) != srs_success) {
        return srs_error_wrap(err, "hls: write audio");
    }
    current_written_ = true;

    // Record the span of the audio actually written. The end of the last AAC frame may be later than the aggregate's
    // start DTS, which is all that update_duration receives, so an audio-only segment finalized before the first
    // video frame uses this measured span for its duration. Keep the end as a high-water mark: a later cached message
    // whose timing moves backward must not shrink the media already written.
    int64_t start_ms = SrsFragment::sanitize_dts(cache->audio_->dts_ / 90);
    int64_t end_dts = cache->audio_->end_dts_ > cache->audio_->dts_ ? cache->audio_->end_dts_ : cache->audio_->dts_;
    int64_t end_ms = SrsFragment::sanitize_dts(end_dts / 90);
    if (end_ms < start_ms) {
        end_ms = start_ms;
    }
    if (written_audio_start_ms_ < 0 || start_ms < written_audio_start_ms_) {
        written_audio_start_ms_ = start_ms;
    }
    if (end_ms > written_audio_end_ms_) {
        written_audio_end_ms_ = end_ms;
    }

    // write success, clear and free the msg
    srs_freep(cache->audio_);

    return err;
}

srs_error_t SrsHlsMuxer::flush_video(SrsTsMessageCache *cache)
{
    srs_error_t err = srs_success;

    // if current is NULL, segment is not open, ignore the flush event.
    if (!current_) {
        srs_warn("flush video ignored, for segment is not open.");
        return err;
    }

    if (!cache->video_ || cache->video_->payload_->length() <= 0) {
        return err;
    }

    srs_assert(current_);

    // update the duration of segment.
    update_duration(cache->video_->dts_);

    if ((err = current_->tscw_->write_video(cache->video_)) != srs_success) {
        return srs_error_wrap(err, "hls: write video");
    }
    current_written_ = true;
    video_written_in_publish_ = true;

    // write success, clear and free the msg
    srs_freep(cache->video_);

    return err;
}

void SrsHlsMuxer::update_duration(uint64_t dts)
{
    // If segment is not open, ignore the update event.
    if (!is_segment_open()) {
        return;
    }
    current_->append(dts / 90);
}

srs_error_t SrsHlsMuxer::segment_close()
{
    return segment_close(false);
}

srs_error_t SrsHlsMuxer::segment_close(bool keep_short)
{
    srs_error_t err = do_segment_close(keep_short);

    // We always cleanup current segment.
    srs_freep(current_);

    return err;
}

bool SrsHlsMuxer::discard_segment()
{
    if (!current_) {
        srs_warn("ignore the segment discard, for segment is not open.");
        return false;
    }

    // The write may have stopped in the middle of a PES or TS packet, so the temp file must never
    // be published or written again. Published segments are untouched.
    if (current_->writer_) {
        current_->writer_->close();
    }

    srs_error_t err = current_->unlink_tmpfile();
    if (err != srs_success) {
        srs_warn("ignore unlink discarded tmp ts failed %s", srs_error_desc(err).c_str());
        srs_freep(err);
    }
    srs_freep(current_);

    // The discarded segment was never listed, so reuse its sequence number, exactly as the invalid
    // close path does. The next published entry then stays adjacent to the last good entry.
    sequence_no_--;

    // The discarded segment owns none of the media written into it, and the next segment starts a
    // new track set and duration.
    current_written_ = false;
    video_written_in_publish_ = false;
    written_audio_start_ms_ = -1;
    written_audio_end_ms_ = -1;

    return true;
}

srs_error_t SrsHlsMuxer::do_segment_close(bool keep_short)
{
    srs_error_t err = srs_success;

    if (!current_) {
        srs_warn("ignore the segment close, for segment is not open.");
        return err;
    }

    // The new entry may carry the track-set change of this publication. Remember the last listed
    // entry's value so a failed playlist write can put it back when the new entry is rolled back.
    bool previous_last_segment_audio_only = last_segment_audio_only_;

    if ((err = do_segment_close2(keep_short)) != srs_success) {
        return srs_error_wrap(err, "hls: do segment close");
    }

    // do_segment_close2 appends a finalized segment and clears current_; a dropped segment stays
    // current_ until segment_close frees it.
    bool appended = (current_ == NULL);
    SrsHlsSegment *closed = appended ? dynamic_cast<SrsHlsSegment *>(segments_->at(segments_->size() - 1)) : NULL;

    // shrink the segments.
    segments_->shrink(hls_window_);

    // refresh the m3u8, donot contains the removed ts
    err = refresh_m3u8();

    // check ret of refresh m3u8
    if (err != srs_success) {
        srs_error_t refresh_err = srs_error_wrap(err, "hls: refresh m3u8");

        // The entry is listed only after the playlist write succeeded. A failed refresh leaves a
        // segment that was never listed, so remove it entirely: a later recovered playlist must not
        // list it, its file must not leak, and its sequence number is reused so the next entry stays
        // adjacent to the last listed one. Previously listed entries and their files are untouched.
        if (closed && segments_->remove(closed)) {
            srs_error_t unlink_err = closed->unlink_file();
            if (unlink_err != srs_success) {
                srs_warn("ignore unlink unlisted ts failed %s", srs_error_desc(unlink_err).c_str());
                srs_freep(unlink_err);
            }
            srs_freep(closed);
            sequence_no_--;
            last_segment_audio_only_ = previous_last_segment_audio_only;
        }

        // The previous playlist is still on disk and still references every entry this shrink moved
        // out of the window. Restore that prefix and keep its files; the next successful refresh
        // replaces the playlist and only then may those expired entries be removed.
        segments_->restore_expired();
        return refresh_err;
    }

    // The new entry is listed only if shrink kept it in the window. Deliver its async hooks only
    // now, so an entry that never reached the playlist, and whose sequence number may be reused,
    // is never announced as published.
    bool listed = closed && segments_->size() > 0 && segments_->at(segments_->size() - 1) == closed;
    if (listed && (err = async_->execute(new SrsDvrAsyncCallOnHls(
                                _srs_context->get_id(), req_, closed->fullpath(), closed->uri_, m3u8_, m3u8_url_,
                                closed->sequence_no_, closed->duration()))) != srs_success) {
        segments_->clear_expired(hls_cleanup_);
        published_in_publish_ = true;
        return srs_error_wrap(err, "segment close");
    }
    if (listed && (err = async_->execute(new SrsDvrAsyncCallOnHlsNotify(_srs_context->get_id(), req_, closed->uri_))) !=
                      srs_success) {
        segments_->clear_expired(hls_cleanup_);
        published_in_publish_ = true;
        return srs_error_wrap(err, "segment close");
    }

    // remove the ts file.
    segments_->clear_expired(hls_cleanup_);

    // The entry is listed only after the playlist write succeeded.
    if (listed) {
        published_in_publish_ = true;
    }

    return err;
}

srs_error_t SrsHlsMuxer::do_segment_close2(bool keep_short)
{
    srs_error_t err = srs_success;

    // when close current segment, the current segment must not be NULL.
    srs_assert(current_);

    // We should always close the underlayer writer.
    if (current_ && current_->writer_) {
        current_->writer_->close();
    }

    // An audio-only segment finalized on unpublish may contain a single 720ms aggregate whose message start DTS is
    // also the segment start, leaving the duration at zero even though real media was written. Use the measured end
    // of the AAC actually written, but only when it reaches the ordinary valid minimum, so a short entry is preserved
    // without resurrecting a zero-duration or truly sub-minimum segment. The first video-bearing segment after an
    // audio-only entry has the same problem and is already covered by the startup rule below, including sub-100ms
    // spans that the startup merge keeps.
    bool startup_span = current_->startup_video_;
    if (startup_span || (current_->tscw_ && current_->tscw_->vcodec() == SrsVideoCodecIdDisabled)) {
        if (current_->duration() < SRS_HLS_SEGMENT_MIN_DURATION && written_audio_end_ms_ > 0) {
            int64_t start_ms = (int64_t)(current_->get_start_dts() / SRS_UTIME_MILLISECONDS);
            int64_t span_ms = written_audio_end_ms_ - start_ms;
            if (span_ms > 0 && span_ms > (int64_t)srsu2msi(current_->duration()) &&
                (startup_span || span_ms >= srsu2msi(SRS_HLS_SEGMENT_MIN_DURATION))) {
                current_->append(start_ms + span_ms);
            }
        }
    }

    // valid, add to segments if segment duration is ok
    // when too small, it maybe not enough data to play.
    // when too large, it maybe timestamp corrupt.
    // make the segment more acceptable, when in [min, max_td * 3], it's ok.
    // An audio-only segment finalized to keep its already written startup audio may be shorter than the normal minimum,
    // and so may the first video segment whose measured span is the pending AAC, but an oversized (corrupt timestamp)
    // segment is still dropped. A startup video segment with no remaining AAC and no measured span has zero duration
    // and keeps the ordinary drop policy.
    bool matchMinDuration = keep_short || current_->duration() >= SRS_HLS_SEGMENT_MIN_DURATION ||
                            (current_->startup_video_ && current_->duration() > 0);
    bool matchMaxDuration = current_->duration() <= max_td_ * 3 * 1000;
    if (matchMinDuration && matchMaxDuration) {
        // rename from tmp to real path
        if ((err = current_->rename()) != srs_success) {
            return srs_error_wrap(err, "rename");
        }

        // Remember the track set of the last published entry, so the first video-bearing segment after an audio-only
        // entry is marked as a track change even when a normal reap opened it empty.
        last_segment_audio_only_ = current_->tscw_ && current_->tscw_->vcodec() == SrsVideoCodecIdDisabled;

        // close the muxer of finished segment.
        srs_freep(current_->tscw_);

        segments_->append(current_);
        current_ = NULL;
    } else {
        // reuse current segment index.
        sequence_no_--;

        srs_trace("Drop ts segment, sequence_no=%d, uri=%s, duration=%dms",
                  current_->sequence_no_, current_->uri_.c_str(), srsu2msi(current_->duration()));

        // rename from tmp to real path
        if ((err = current_->unlink_tmpfile()) != srs_success) {
            return srs_error_wrap(err, "rename");
        }
    }

    return err;
}

srs_error_t SrsHlsMuxer::write_hls_key()
{
    srs_error_t err = srs_success;

    if (hls_keys_ && current_->sequence_no_ % hls_fragments_per_key_ == 0) {
        if (RAND_bytes(key_, 16) != 1) {
            return srs_error_new(ERROR_SYSTEM_FILE_WRITE, "rand key failed");
        }
        if (RAND_bytes(iv_, 16) != 1) {
            return srs_error_new(ERROR_SYSTEM_FILE_WRITE, "rand iv failed");
        }

        string key_file = srs_path_build_stream(hls_key_file_, req_->vhost_, req_->app_, req_->stream_);
        key_file = srs_strings_replace(key_file, "[seq]", srs_strconv_format_int(current_->sequence_no_));
        string key_url = hls_key_file_path_ + "/" + key_file;

        SrsUniquePtr<ISrsFileWriter> fw(app_factory_->create_file_writer());
        if ((err = fw->open(key_url)) != srs_success) {
            return srs_error_wrap(err, "open file %s", key_url.c_str());
        }

        err = fw->write(key_, 16, NULL);
        fw->close();

        if (err != srs_success) {
            return srs_error_wrap(err, "write key");
        }
    }

    if (hls_keys_) {
        current_->config_cipher(key_, iv_);
    }

    return err;
}

// LCOV_EXCL_START
srs_error_t SrsHlsMuxer::refresh_m3u8()
{
    srs_error_t err = srs_success;

    // no segments, also no m3u8, return.
    if (segments_->empty()) {
        return err;
    }

    std::string temp_m3u8 = m3u8_ + ".temp";
    if ((err = do_refresh_m3u8(temp_m3u8)) == srs_success) {
        if (rename(temp_m3u8.c_str(), m3u8_.c_str()) < 0) {
            err = srs_error_new(ERROR_HLS_WRITE_FAILED, "hls: rename m3u8 file failed. %s => %s", temp_m3u8.c_str(), m3u8_.c_str());
        }
    }

    // remove the temp file, and keep the error of the write or rename.
    SrsUniquePtr<SrsPath> path(app_factory_->create_path());
    if (path->exists(temp_m3u8)) {
        srs_error_t r0 = path->unlink(temp_m3u8);
        if (r0 != srs_success) {
            srs_warn("refresh: ignore remove m3u8 failed, %s", srs_error_desc(r0).c_str());
            srs_freep(r0);
        }
    }

    return err;
}
// LCOV_EXCL_STOP

srs_error_t SrsHlsMuxer::do_refresh_m3u8(string m3u8_file)
{
    srs_error_t err = srs_success;

    // no segments, return.
    if (segments_->empty()) {
        return err;
    }

    SrsUniquePtr<ISrsFileWriter> writer(app_factory_->create_file_writer());
    if ((err = writer->open(m3u8_file)) != srs_success) {
        return srs_error_wrap(err, "hls: open m3u8 file %s", m3u8_file.c_str());
    }

    // #EXTM3U\n
    // #EXT-X-VERSION:3\n
    std::stringstream ss;
    ss << "#EXTM3U" << SRS_CONSTS_LF;
    // TODO: for fmp4 set #EXT-X-VERSION:7, need support tag #EXT-X-MAP:URI="init.mp4", which
    // at least version:5
    // DOC: https://developer.apple.com/documentation/http-live-streaming/about-the-ext-x-version-tag
    ss << "#EXT-X-VERSION:3" << SRS_CONSTS_LF;

    // #EXT-X-MEDIA-SEQUENCE:4294967295\n
    SrsHlsSegment *first = dynamic_cast<SrsHlsSegment *>(segments_->first());
    if (first == NULL) {
        return srs_error_new(ERROR_HLS_WRITE_FAILED, "segments cast");
    }

    ss << "#EXT-X-MEDIA-SEQUENCE:" << first->sequence_no_ << SRS_CONSTS_LF;

    // #EXT-X-TARGETDURATION:4294967295\n
    /**
     * @see hls-m3u8-draft-pantos-http-live-streaming-12.pdf, page 25
     * The Media Playlist file MUST contain an EXT-X-TARGETDURATION tag.
     * Its value MUST be equal to or greater than the EXTINF duration of any
     * media segment that appears or will appear in the Playlist file,
     * rounded to the nearest integer. Its value MUST NOT change. A
     * typical target duration is 10 seconds.
     */
    srs_utime_t max_duration = segments_->max_duration();
    int target_duration = (int)ceil(srsu2msi(srs_max(max_duration, max_td_)) / 1000.0);

    ss << "#EXT-X-TARGETDURATION:" << target_duration << SRS_CONSTS_LF;

    // TODO: add #EXT-X-MAP:URI="init.mp4" for fmp4

    // write all segments
    for (int i = 0; i < segments_->size(); i++) {
        SrsHlsSegment *segment = dynamic_cast<SrsHlsSegment *>(segments_->at(i));
        if ((err = do_refresh_m3u8_segment(segment, ss)) != srs_success) {
            return srs_error_wrap(err, "hls: refresh m3u8 segment");
        }
    }

    // write m3u8 to writer.
    std::string m3u8 = ss.str();
    if ((err = writer->write((char *)m3u8.c_str(), (int)m3u8.length(), NULL)) != srs_success) {
        return srs_error_wrap(err, "hls: write m3u8");
    }

    // The writer may buffer the complete playlist, so a later close() cannot report a full disk
    // before the temp file replaces the previous playlist. seek2 flushes the buffered write and
    // returns that error here; the existing refresh rollback then keeps the old playlist in place.
    if ((err = writer->seek2(0)) != srs_success) {
        return srs_error_wrap(err, "hls: flush m3u8");
    }

    return err;
}

srs_error_t SrsHlsMuxer::do_refresh_m3u8_segment(SrsHlsSegment *segment, std::stringstream &ss)
{
    srs_error_t err = srs_success;

    // The sequence header marks a new decoding timeline; discontinuity_ marks a new track set, such as the first
    // entry that carries video after an audio-only entry. Either one writes a single discontinuity tag.
    if (segment->is_sequence_header() || segment->discontinuity_) {
        // #EXT-X-DISCONTINUITY\n
        ss << "#EXT-X-DISCONTINUITY" << SRS_CONSTS_LF;
    }

    if (hls_keys_ && segment->encrypted_ && ((segment->sequence_no_ % hls_fragments_per_key_) == 0)) {
        char hexiv[33];
        srs_hex_encode_to_string(hexiv, segment->iv_, 16);
        hexiv[32] = '\0';

        string key_file = srs_path_build_stream(hls_key_file_, req_->vhost_, req_->app_, req_->stream_);
        key_file = srs_strings_replace(key_file, "[seq]", srs_strconv_format_int(segment->sequence_no_));

        string key_path = srs_hls_build_key_uri(hls_key_url_, hls_key_file_path_, key_file, m3u8_dir_);

        ss << "#EXT-X-KEY:METHOD=AES-128,URI=" << "\"" << key_path << "\",IV=0x" << hexiv << SRS_CONSTS_LF;
    }

    // "#EXTINF:4294967295.208,\n"
    ss.precision(3);
    ss.setf(std::ios::fixed, std::ios::floatfield);
    ss << "#EXTINF:" << srsu2msi(segment->duration()) / 1000.0 << ", no desc" << SRS_CONSTS_LF;

    // {file name}\n
    std::string seg_uri = segment->uri_;
    if (true) {
        std::stringstream stemp;
        stemp << srsu2msi(segment->duration());
        seg_uri = srs_strings_replace(seg_uri, "[duration]", stemp.str());
    }
    // ss << segment->uri << SRS_CONSTS_LF;
    ss << seg_uri << SRS_CONSTS_LF;

    return err;
}

ISrsHlsController::ISrsHlsController()
{
}

ISrsHlsController::~ISrsHlsController()
{
}

SrsHlsController::SrsHlsController()
{
    tsmc_ = new SrsTsMessageCache();
    muxer_ = new SrsHlsMuxer();

    hls_dts_directly_ = false;
    previous_audio_dts_ = 0;
    aac_samples_ = 0;

    startup_audio_active_ = false;
    startup_cut_pending_ = false;
    startup_audio_min_dts_ = 0x7fffffffffffffffLL;
    startup_audio_max_dts_ = -0x7fffffffffffffffLL - 1;
    startup_audio_bytes_ = 0;

    startup_video_timeout_ = 0;
    startup_audio_max_duration_ = SRS_HLS_STARTUP_AUDIO_MAX_DURATION_MS * SRS_UTIME_MILLISECONDS;
    startup_publish_start_ = 0;
    startup_publish_cid_ = "";
    startup_video_protect_ = false;
    startup_video_config_ = "";
    startup_video_timeout_logged_ = false;
    startup_video_timed_out_ = false;
    startup_video_written_ = false;

    config_ = _srs_config;
}

SrsHlsController::~SrsHlsController()
{
    reset_startup_audio();

    srs_freep(muxer_);
    srs_freep(tsmc_);

    config_ = NULL;
}

// CRITICAL: This method is called AFTER the source has been added to the source pool
// in the fetch_or_create pattern (see PR 4449).
//
// IMPORTANT: All field initialization in this method MUST NOT cause coroutine context switches.
// This prevents the race condition where multiple coroutines could create duplicate sources
// for the same stream when context switches occurred during initialization.
srs_error_t SrsHlsController::initialize()
{
    srs_error_t err = muxer_->initialize();
    if (err != srs_success) {
        return srs_error_wrap(err, "hls muxer initialize");
    }
    return srs_success;
}

void SrsHlsController::dispose()
{
    reset_startup_audio();
    // The publish epoch belongs to the external publish. An idle dispose of a publisher that is
    // still live must not restart or forget its first-frame deadline; the controller cycle keeps
    // checking it while suspended, and a resume continues the same wait. An external unpublish
    // has already reset the epoch before this dispose.
    muxer_->dispose();
}

srs_error_t SrsHlsController::cycle()
{
    // The alarm must fire even when no further media arrives, so the regular cycle checks the
    // publish deadline. Monotonic time makes the check immune to wall-clock changes.
    check_startup_video_deadline();
    return srs_success;
}

bool SrsHlsController::check_startup_video_deadline()
{
    if (!startup_video_protect_ || startup_video_written_ || startup_video_timeout_ <= 0 || startup_publish_start_ <= 0) {
        return false;
    }

    srs_utime_t now = srs_time_monotonic();
    if (now < startup_publish_start_) {
        return false;
    }
    srs_utime_t waited = now - startup_publish_start_;
    if (waited < startup_video_timeout_) {
        return false;
    }
    if (startup_video_timeout_logged_) {
        return false;
    }

    // Log once, even when no media arrives, and drop the unpublished startup data instead of
    // writing or publishing anything. The protection stays armed until this publish delivers a
    // real keyframe, so a pure-audio first segment is still not published.
    startup_video_timeout_logged_ = true;
    startup_video_timed_out_ = true;
    srs_warn("hls: startup video timeout, url=%s, cid=%s, waited=%dms, timeout=%dms",
             startup_stream_url_.c_str(), startup_publish_cid_.c_str(), srsu2msi(waited),
             srsu2msi(startup_video_timeout_));

    discard_startup_audio();
    startup_audio_active_ = true;

    if (muxer_->discard_segment()) {
        reopen_after_discard();
    }

    return true;
}

// Validate the structure of an AVCDecoderConfigurationRecord (the avcC bytes carried by the FLV
// sequence header). Nonempty extra data alone is not enough: a truncated or malformed record cannot
// decode the frames that follow it.
static bool srs_hls_startup_avc_config_usable(const std::vector<char> &extra)
{
    size_t nn = extra.size();
    if (nn < 7) {
        return false;
    }

    const uint8_t *p = (const uint8_t *)&extra[0];
    if (p[0] != 1) {
        return false;
    }

    // lengthSizeMinusOne is two bits; the value 2 is reserved.
    if ((p[4] & 0x03) == 2) {
        return false;
    }

    int num_sps = p[5] & 0x1f;
    if (num_sps <= 0) {
        return false;
    }

    size_t pos = 6;
    bool has_sps = false, has_pps = false;
    for (int i = 0; i < num_sps; i++) {
        if (pos + 2 > nn) {
            return false;
        }
        size_t len = ((size_t)p[pos] << 8) | (size_t)p[pos + 1];
        pos += 2;
        if (len <= 0 || pos + len > nn) {
            return false;
        }
        // The NAL unit header of an SPS has type 7 and must not set forbidden_zero_bit.
        if ((p[pos] & 0x80) != 0) {
            return false;
        }
        if ((p[pos] & 0x1f) == 7) {
            has_sps = true;
        }
        pos += len;
    }

    if (pos + 1 > nn) {
        return false;
    }
    int num_pps = p[pos++];
    for (int i = 0; i < num_pps; i++) {
        if (pos + 2 > nn) {
            return false;
        }
        size_t len = ((size_t)p[pos] << 8) | (size_t)p[pos + 1];
        pos += 2;
        if (len <= 0 || pos + len > nn) {
            return false;
        }
        // The NAL unit header of a PPS has type 8 and must not set forbidden_zero_bit.
        if ((p[pos] & 0x80) != 0) {
            return false;
        }
        if ((p[pos] & 0x1f) == 8) {
            has_pps = true;
        }
        pos += len;
    }

    return has_sps && has_pps;
}

// Validate the structure of an HEVCDecoderConfigurationRecord. A usable record has at least one
// array for each parameter set type, and every declared NAL unit fits in the record.
static bool srs_hls_startup_hevc_config_usable(const std::vector<char> &extra)
{
    size_t nn = extra.size();
    if (nn < 23) {
        return false;
    }

    const uint8_t *p = (const uint8_t *)&extra[0];
    if (p[0] != 1) {
        return false;
    }

    // The fixed record header is 22 bytes and numOfArrays follows it.
    size_t pos = 22;
    int num_arrays = p[pos++];
    bool has_vps = false, has_sps = false, has_pps = false;
    for (int i = 0; i < num_arrays; i++) {
        if (pos + 3 > nn) {
            return false;
        }
        int nalu_type = p[pos] & 0x3f;
        int num_nalus = ((int)p[pos + 1] << 8) | (int)p[pos + 2];
        pos += 3;
        if (num_nalus <= 0) {
            return false;
        }

        for (int j = 0; j < num_nalus; j++) {
            if (pos + 2 > nn) {
                return false;
            }
            size_t len = ((size_t)p[pos] << 8) | (size_t)p[pos + 1];
            pos += 2;
            if (len < 2 || pos + len > nn) {
                return false;
            }
            // The two-byte HEVC NAL header must clear forbidden_zero_bit and carry a non-zero
            // nuh_temporal_id_plus1, as every parameter-set NAL unit does.
            if ((p[pos] & 0x80) != 0 || (p[pos + 1] & 0x07) == 0) {
                return false;
            }
            if (nalu_type == 32) {
                has_vps = true;
            } else if (nalu_type == 33) {
                has_sps = true;
            } else if (nalu_type == 34) {
                has_pps = true;
            }
            pos += len;
        }
    }

    return has_vps && has_sps && has_pps;
}

bool SrsHlsController::is_usable_video_config(SrsFormat *format)
{
    if (!format || !format->vcodec_) {
        return false;
    }

    SrsVideoCodecId vcodec = format->vcodec_->id_;
    if (vcodec == SrsVideoCodecIdAVC) {
        return srs_hls_startup_avc_config_usable(format->vcodec_->avc_extra_data_);
    }
    if (vcodec == SrsVideoCodecIdHEVC) {
        return srs_hls_startup_hevc_config_usable(format->vcodec_->avc_extra_data_);
    }
    return false;
}

std::string SrsHlsController::video_config_identity(SrsFormat *format)
{
    std::string identity;
    if (!format || !format->vcodec_) {
        return identity;
    }

    identity.push_back((char)format->vcodec_->id_);
    const std::vector<char> &extra = format->vcodec_->avc_extra_data_;
    if (!extra.empty()) {
        identity.append(&extra[0], extra.size());
    }
    return identity;
}

void SrsHlsController::reopen_after_discard()
{
    srs_error_t err = muxer_->segment_open();
    if (err != srs_success) {
        srs_warn("hls: reopen segment after discard failed, %s", srs_error_desc(err).c_str());
        srs_freep(err);
    }
}

bool SrsHlsController::can_arm_startup_video()
{
    return startup_video_timeout_ > 0 && !startup_video_protect_ && !startup_video_written_ &&
           startup_publish_start_ > 0 && !muxer_->has_published_segment();
}

void SrsHlsController::arm_startup_video()
{
    if (startup_video_protect_) {
        return;
    }

    startup_video_protect_ = true;
    startup_video_timeout_logged_ = false;
    startup_video_timed_out_ = false;
    startup_video_written_ = false;

    // The pending aggregate may have been cached under the ordinary, unprotected policy before this
    // header confirmed video. A non-AAC aggregate cannot join the retained AAC window; drop it and
    // the codec it applied, so no old audio codec is mixed into the first video segment's PMT.
    if (tsmc_ && tsmc_->audio_ && muxer_->latest_acodec() != SrsAudioCodecIdAAC) {
        srs_freep(tsmc_->audio_);
        muxer_->set_latest_acodec(startup_audio_.empty() ? SrsAudioCodecIdDisabled : SrsAudioCodecIdAAC);
    }

    // Audio written into the current unlisted segment before the config header must never become a
    // pure-audio first entry. Drop that temp and reopen, keeping published history untouched.
    if (muxer_->discard_unlisted_audio()) {
        srs_trace("hls: startup video protection armed, discarded unlisted audio, url=%s", startup_stream_url_.c_str());
    }

    // Keep retaining the audio that is still unwritten, and do not hand it to the ordinary flow.
    startup_audio_active_ = true;
    startup_cut_pending_ = false;
    recompute_startup_audio_tracking();

    // The retained audio was collected under the old unprotected policy until now. Apply this
    // publish's protection bound immediately, so an idle stream cannot leave an over-bound buffer.
    evict_startup_audio();
}

// A minimal AVC slice header check for the IDR the protection is waiting for. The first two ue(v)
// fields are first_mb_in_slice and slice_type; an unreadable or out-of-range slice_type means the
// packet cannot decode the keyframe, even when its NAL type and length are plausible. This is not
// a slice decoder and does not validate the rest of the header.
static bool srs_hls_startup_avc_slice_usable(const SrsNaluSample *sample)
{
    if (!sample->bytes_ || sample->size_ <= 1) {
        return false;
    }

    SrsBuffer stream(sample->bytes_, sample->size_);
    stream.skip(1);

    SrsBitBuffer bits(&stream);
    int32_t first_mb_in_slice = 0, slice_type = 0;
    srs_error_t err = srs_avc_nalu_read_uev(&bits, first_mb_in_slice);
    if (err != srs_success) {
        srs_freep(err);
        return false;
    }
    err = srs_avc_nalu_read_uev(&bits, slice_type);
    if (err != srs_success) {
        srs_freep(err);
        return false;
    }

    // H.264 Table 7-6 defines slice_type 0..9; anything else is not a valid slice.
    return slice_type >= 0 && slice_type <= 9;
}

bool SrsHlsController::is_startup_video_frame(SrsParsedVideoPacket *frame, SrsFormat *format)
{
    if (!frame || !format || !format->video_ || !format->vcodec_) {
        return false;
    }

    SrsVideoCodecId vcodec = format->vcodec_->id_;
    if (vcodec != SrsVideoCodecIdAVC && vcodec != SrsVideoCodecIdHEVC) {
        return false;
    }

    // The TS writer emits a PCR only for a frame the FLV tag marks as a keyframe. A packet whose
    // NAL bytes look like an IDR but whose tag does not would produce a first listed segment with
    // no PCR, so both the tag and the actual payload must agree.
    if (frame->frame_type_ != SrsVideoAvcFrameTypeKeyFrame) {
        return false;
    }

    // Only media NALUs carry a decodable picture. A sequence header or end-of-sequence packet is
    // not a picture, even when the FLV frame type says keyframe.
    SrsVideoAvcFrameTrait packet_type = frame->avc_packet_type_;
    if (packet_type != SrsVideoAvcFrameTraitNALU && packet_type != SrsVideoHEVCFrameTraitPacketTypeCodedFrames &&
        packet_type != SrsVideoHEVCFrameTraitPacketTypeCodedFramesX) {
        return false;
    }

    int nn = frame->nb_samples_;
    if (nn <= 0) {
        return false;
    }
    if (nn > SrsMaxNbSamples) {
        nn = SrsMaxNbSamples;
    }

    // Look at the actual NAL payload instead of the parsed has_idr_ flag: a lone FLV keyframe flag,
    // a config-only packet, or an HEVC frame whose last NALU is not an IRAP must not count. The
    // HEVC flag in SrsParsedVideoPacket is overwritten by each NALU, so it is not reliable here.
    // The IDR/IRAP header must also be structurally usable: forbidden_zero_bit clear, a real slice
    // header for AVC, and a non-zero nuh_temporal_id_plus1 for HEVC. A one-byte "0x65" payload is
    // only a type bit, not decodable media.
    for (int i = 0; i < nn; i++) {
        SrsNaluSample *sample = &frame->samples_[i];
        if (!sample->bytes_ || sample->size_ < 5) {
            continue;
        }

        uint8_t first = (uint8_t)sample->bytes_[0];
        if (first & 0x80) {
            continue;
        }

        if (vcodec == SrsVideoCodecIdAVC) {
            if (SrsAvcNaluTypeParse(first) != SrsAvcNaluTypeIDR) {
                continue;
            }
            if (srs_hls_startup_avc_slice_usable(sample)) {
                return true;
            }
            continue;
        }

        SrsHevcNaluType nalu_type = SrsHevcNaluTypeParse(first);
        if (nalu_type < SrsHevcNaluType_CODED_SLICE_BLA || nalu_type > SrsHevcNaluType_CODED_SLICE_CRA) {
            continue;
        }
        // The two-byte HEVC NAL header carries forbidden_zero_bit and then nuh_temporal_id_plus1
        // in the low three bits of the second byte, which must not be zero.
        if ((sample->bytes_[1] & 0x07) == 0) {
            continue;
        }
        return true;
    }

    return false;
}

void SrsHlsController::reset_startup_video()
{
    startup_video_timeout_ = 0;
    startup_audio_max_duration_ = SRS_HLS_STARTUP_AUDIO_MAX_DURATION_MS * SRS_UTIME_MILLISECONDS;
    startup_publish_start_ = 0;
    startup_stream_url_ = "";
    startup_publish_cid_ = "";
    startup_video_protect_ = false;
    startup_video_config_ = "";
    startup_video_timeout_logged_ = false;
    startup_video_timed_out_ = false;
    startup_video_written_ = false;
}

void SrsHlsController::reset_startup_audio()
{
    for (size_t i = 0; i < startup_audio_.size(); i++) {
        srs_freep(startup_audio_[i]);
    }
    startup_audio_.clear();

    // A failed unpublish or close can leave the aggregate still cached. It belongs to the old
    // publication, so free it here instead of writing it into the next publication's segment. A
    // failed first-video flush can likewise leave its NAL payload cached.
    if (tsmc_) {
        srs_freep(tsmc_->audio_);
        srs_freep(tsmc_->video_);
    }

    reset_startup_audio_tracking();
    startup_audio_active_ = false;
    startup_cut_pending_ = false;
}

void SrsHlsController::reset_startup_audio_tracking()
{
    startup_audio_min_dts_ = 0x7fffffffffffffffLL;
    startup_audio_max_dts_ = -0x7fffffffffffffffLL - 1;
    startup_audio_bytes_ = 0;
}

// Whether the retained startup media, measured from the earliest start to the latest end, exceeds
// the byte or media-span bound. Invalid or duplicate timestamps stay bounded by bytes.
static bool srs_hls_startup_over_bound(size_t bytes, int64_t min_dts, int64_t max_dts, int64_t max_duration_ticks)
{
    if (bytes > (size_t)SRS_HLS_STARTUP_AUDIO_MAX_BYTES) {
        return true;
    }

    if (min_dts <= max_dts && (max_dts - min_dts) > max_duration_ticks) {
        return true;
    }

    return false;
}

int64_t SrsHlsController::startup_audio_max_duration_ticks()
{
    // Without protection, keep the original comparison exactly: the old bound was
    // (span_ticks / 90) > 2000, which is span_ticks > 2000 * 90 + 89. A plain 180000-tick bound
    // would fire up to one millisecond earlier and change the old audio-only behavior.
    if (!startup_video_protect_) {
        return SRS_HLS_STARTUP_AUDIO_MAX_DURATION_MS * 90 + 89;
    }

    // With protection, use the per-vhost bound. srs_utime_t is microseconds and the TS clock is
    // 90kHz, so a second is 90000 ticks, not 90: 2s is 180000 ticks, not 180.
    srs_utime_t duration = startup_audio_max_duration_;
    if (duration < 0) {
        duration = 0;
    }
    return (int64_t)((double)duration * 90000.0 / (double)SRS_UTIME_SECONDS);
}

bool SrsHlsController::is_startup_audio_over_bound()
{
    return srs_hls_startup_over_bound(startup_audio_bytes_, startup_audio_min_dts_, startup_audio_max_dts_,
                                      startup_audio_max_duration_ticks());
}

bool SrsHlsController::is_startup_audio_over_bound_at(int64_t video_dts)
{
    // The first video frame may arrive after a gap with no audio in between. Include its DTS in the
    // span, so a short prefix is not glued to a much later video and stretches the first entry.
    int64_t min_dts = startup_audio_min_dts_;
    int64_t max_dts = startup_audio_max_dts_;
    if (video_dts < min_dts) {
        min_dts = video_dts;
    }
    if (video_dts > max_dts) {
        max_dts = video_dts;
    }
    return srs_hls_startup_over_bound(startup_audio_bytes_, min_dts, max_dts, startup_audio_max_duration_ticks());
}

// The start, end and payload bytes of one retained startup message. The end of an aggregate is the
// end of its last AAC frame; a message without a measured end uses its start.
static void srs_hls_startup_message_span(SrsTsMessage *msg, int64_t *start_dts, int64_t *end_dts, size_t *bytes)
{
    *start_dts = msg->dts_;
    *end_dts = msg->end_dts_ > msg->dts_ ? msg->end_dts_ : msg->dts_;
    *bytes = msg->payload_ ? (size_t)msg->payload_->length() : 0;
}

void SrsHlsController::add_startup_audio_tracking(SrsTsMessage *msg)
{
    int64_t start_dts = 0, end_dts = 0;
    size_t bytes = 0;
    srs_hls_startup_message_span(msg, &start_dts, &end_dts, &bytes);

    if (start_dts < startup_audio_min_dts_) {
        startup_audio_min_dts_ = start_dts;
    }
    if (end_dts > startup_audio_max_dts_) {
        startup_audio_max_dts_ = end_dts;
    }
    startup_audio_bytes_ += bytes;
}

void SrsHlsController::recompute_startup_audio_tracking()
{
    reset_startup_audio_tracking();

    for (size_t i = 0; i < startup_audio_.size(); i++) {
        add_startup_audio_tracking(startup_audio_[i]);
    }
    if (tsmc_ && tsmc_->audio_) {
        add_startup_audio_tracking(tsmc_->audio_);
    }
}

void SrsHlsController::evict_startup_audio()
{
    // Under protection the retained audio is a sliding window: drop the oldest until both caps
    // hold. Nothing is handed to the ordinary flow, so no pure-audio segment can be published.
    // The pending aggregate is the newest data and is dropped only when it alone exceeds the caps,
    // so an invalid or duplicate timestamp still stays within the byte bound.
    while (is_startup_audio_over_bound()) {
        if (!startup_audio_.empty()) {
            srs_freep(startup_audio_.front());
            startup_audio_.erase(startup_audio_.begin());
            recompute_startup_audio_tracking();
            continue;
        }

        if (tsmc_ && tsmc_->audio_) {
            srs_freep(tsmc_->audio_);
            recompute_startup_audio_tracking();
            continue;
        }

        // Nothing left to evict, so stop instead of spinning on a bound that cannot shrink.
        break;
    }
}

void SrsHlsController::trim_startup_audio_for_video(int64_t video_dts)
{
    int64_t window = startup_audio_max_duration_ticks();
    int64_t earliest = video_dts - window;
    int64_t latest = video_dts + window;

    // Keep the audio around the actual keyframe media time, in its original order and with its
    // original timestamps. Every message is tested against its own span: a timestamp jump can place
    // an out-of-window aggregate between two in-window ones, which trimming only the head and tail
    // would retain.
    std::vector<SrsTsMessage *> kept;
    for (size_t i = 0; i < startup_audio_.size(); i++) {
        SrsTsMessage *msg = startup_audio_[i];
        int64_t start_dts = 0, end_dts = 0;
        size_t bytes = 0;
        srs_hls_startup_message_span(msg, &start_dts, &end_dts, &bytes);
        if (end_dts < earliest || start_dts > latest) {
            srs_freep(msg);
            continue;
        }
        kept.push_back(msg);
    }
    startup_audio_.swap(kept);

    if (tsmc_ && tsmc_->audio_) {
        int64_t start_dts = 0, end_dts = 0;
        size_t bytes = 0;
        srs_hls_startup_message_span(tsmc_->audio_, &start_dts, &end_dts, &bytes);
        if (end_dts < earliest || start_dts > latest) {
            srs_freep(tsmc_->audio_);
        }
    }

    recompute_startup_audio_tracking();
    evict_startup_audio();

    // If the keyframe is so far from every retained message that no audio payload remains, the
    // segment must not keep advertising the AAC track it heard while waiting. Reset the codec so the
    // first PMT describes the video-only entry that is actually written; audio arriving after the
    // keyframe refreshes the codec again before it is retained.
    bool has_audio_payload = false;
    for (size_t i = 0; i < startup_audio_.size() && !has_audio_payload; i++) {
        SrsTsMessage *msg = startup_audio_[i];
        has_audio_payload = msg->payload_ && msg->payload_->length() > 0;
    }
    if (!has_audio_payload && tsmc_ && tsmc_->audio_ && tsmc_->audio_->payload_) {
        has_audio_payload = tsmc_->audio_->payload_->length() > 0;
    }
    if (!has_audio_payload && muxer_) {
        muxer_->set_latest_acodec(SrsAudioCodecIdDisabled);
    }
}

void SrsHlsController::discard_startup_audio()
{
    // Drop everything this publish still owns without writing or publishing it, so a timeout, a
    // stopped publisher or a failed write cannot leak startup media into a segment or the next
    // publication.
    for (size_t i = 0; i < startup_audio_.size(); i++) {
        srs_freep(startup_audio_[i]);
    }
    startup_audio_.clear();
    if (tsmc_) {
        srs_freep(tsmc_->audio_);
        srs_freep(tsmc_->video_);
    }
    reset_startup_audio_tracking();
    startup_cut_pending_ = false;

    // The discarded audio never reached a listed segment, so it must not leave AAC in the track
    // table of the video-only entry that follows a timeout. Audio that arrives after the deadline
    // refreshes the codec again before it is retained.
    if (muxer_) {
        muxer_->set_latest_acodec(SrsAudioCodecIdDisabled);
    }
}

void SrsHlsController::discard_startup_media()
{
    // The write that failed may have stopped in the middle of the segment. Free everything this
    // publication still owns, then throw away only the in-progress temp file: published segments
    // stay as they are, and end-of-stream or a republish can never replay into the failed file.
    reset_startup_audio();

    // A failed first-video write does not end the wait. Keep retaining the following audio so it
    // cannot reach the ordinary flow and become a pure-audio first segment.
    if (startup_video_protect_ && !startup_video_written_) {
        startup_audio_active_ = true;
    }

    if (!muxer_->discard_segment()) {
        srs_trace("hls: startup write failed without an open segment");
    }
}

srs_error_t SrsHlsController::flush_startup_audio()
{
    srs_error_t err = srs_success;

    // The aggregate still being cached belongs to the ordinary flow and is newer than every retained
    // group, so keep it aside while flushing the retained groups and restore it untouched afterwards.
    // Otherwise setting the next retained group would overwrite and leak the pending tail.
    SrsTsMessage *pending = tsmc_->audio_;
    tsmc_->set_audio(NULL);

    while (!startup_audio_.empty()) {
        SrsTsMessage *msg = startup_audio_.front();
        startup_audio_.erase(startup_audio_.begin());

        // AAC media before the sequence header can cache a message without payload. The muxer treats
        // an empty message as a successful no-op, so free it here and keep draining the valid media
        // queued behind it.
        if (!msg->payload_ || msg->payload_->length() <= 0) {
            srs_freep(msg);
            continue;
        }

        tsmc_->set_audio(msg);
        if ((err = muxer_->flush_audio(tsmc_)) != srs_success) {
            // The group may have written a prefix of its PES. Never retry it in this file, and never
            // keep it for the next publication. The detached pending tail belongs to this failed
            // attempt too, so free it explicitly before discard releases the attached message.
            srs_error_t cause = srs_error_wrap(err, "hls: flush startup audio");
            srs_freep(pending);
            discard_startup_media();
            return cause;
        }

        if (tsmc_->audio_ != NULL) {
            // A nonempty message was not written, so there is no segment to hand the media to. Fail
            // instead of returning success and letting the caller claim the handoff completed.
            srs_error_t cause = srs_error_new(ERROR_HLS_WRITE_FAILED, "hls: startup audio not written, segment is not open");
            srs_freep(pending);
            discard_startup_media();
            return cause;
        }
    }

    tsmc_->set_audio(pending);
    return err;
}

srs_error_t SrsHlsController::flush_pending_startup_audio()
{
    srs_error_t err = srs_success;

    if (!tsmc_->audio_) {
        startup_cut_pending_ = false;
        return err;
    }

    // An aggregate without payload is a successful no-op for the muxer and would otherwise stay
    // cached to be appended under a codec that changed afterwards, so drop it here.
    if (!tsmc_->audio_->payload_ || tsmc_->audio_->payload_->length() <= 0) {
        srs_freep(tsmc_->audio_);
        startup_cut_pending_ = false;
        return err;
    }

    if ((err = muxer_->flush_audio(tsmc_)) != srs_success) {
        srs_error_t cause = srs_error_wrap(err, "hls: flush startup audio");
        discard_startup_media();
        return cause;
    }

    // The muxer also reports success without freeing a message when no segment is open, so a
    // nonempty message still cached here was not written.
    if (tsmc_->audio_) {
        srs_error_t cause = srs_error_new(ERROR_HLS_WRITE_FAILED, "hls: startup audio not written, segment is not open");
        discard_startup_media();
        return cause;
    }

    startup_cut_pending_ = false;
    return err;
}

int SrsHlsController::sequence_no()
{
    return muxer_->sequence_no();
}

string SrsHlsController::ts_url()
{
    return muxer_->ts_url();
}

srs_utime_t SrsHlsController::duration()
{
    return muxer_->duration();
}

int SrsHlsController::deviation()
{
    return muxer_->deviation();
}

srs_error_t SrsHlsController::on_publish(ISrsRequest *req, bool external_publish)
{
    srs_error_t err = srs_success;

    std::string vhost = req->vhost_;
    std::string stream = req->stream_;
    std::string app = req->app_;

    srs_utime_t hls_fragment = config_->get_hls_fragment(vhost);
    double hls_td_ratio = config_->get_hls_td_ratio(vhost);
    srs_utime_t hls_window = config_->get_hls_window(vhost);

    // get the hls m3u8 ts list entry prefix config
    std::string entry_prefix = config_->get_hls_entry_prefix(vhost);
    // get the hls path config
    std::string path = config_->get_hls_path(vhost);
    std::string m3u8_file = config_->get_hls_m3u8_file(vhost);
    std::string ts_file = config_->get_hls_ts_file(vhost);
    bool cleanup = config_->get_hls_cleanup(vhost);
    bool wait_keyframe = config_->get_hls_wait_keyframe(vhost);
    // the audio overflow, for pure audio to reap segment.
    double hls_aof_ratio = config_->get_hls_aof_ratio(vhost);
    // whether use floor(timestamp/hls_fragment) for variable timestamp
    bool ts_floor = config_->get_hls_ts_floor(vhost);
    // the seconds to dispose the hls.
    srs_utime_t hls_dispose = config_->get_hls_dispose(vhost);

    bool hls_keys = config_->get_hls_keys(vhost);
    int hls_fragments_per_key = config_->get_hls_fragments_per_key(vhost);
    string hls_key_file = config_->get_hls_key_file(vhost);
    string hls_key_file_path = config_->get_hls_key_file_path(vhost);
    string hls_key_url = config_->get_hls_key_url(vhost);

    // TODO: FIXME: support load exists m3u8, to recover publish stream.
    // for the HLS donot requires the EXT-X-MEDIA-SEQUENCE be monotonically increase.
    bool recover = config_->get_hls_recover(vhost);

    // A new publish must not inherit any media or tracking of the previous one, including a tail a
    // failed flush left cached. Do this before the muxer drops the previously open segment. An
    // internal (reload or resume) publish keeps the publish epoch of the same publisher, including
    // its pinned settings and first-frame deadline; it only releases the old unpublished queue.
    reset_startup_audio();
    if (external_publish) {
        reset_startup_video();
    }

    if ((err = muxer_->on_publish(req, external_publish)) != srs_success) {
        return srs_error_wrap(err, "muxer publish");
    }

    if ((err = muxer_->update_config(req, entry_prefix, path, m3u8_file, ts_file, hls_fragment,
                                     hls_window, ts_floor, hls_aof_ratio, cleanup, wait_keyframe, hls_keys, hls_fragments_per_key,
                                     hls_key_file, hls_key_file_path, hls_key_url)) != srs_success) {
        return srs_error_wrap(err, "hls: update config");
    }

    if (recover && (err = muxer_->recover_hls()) != srs_success) {
        return srs_error_wrap(err, "hls: recover stream");
    }

    if ((err = muxer_->segment_open()) != srs_success) {
        return srs_error_wrap(err, "hls: segment open");
    }

    reset_startup_audio_tracking();
    startup_audio_active_ = true;

    // Fix the startup settings of this publish at the external publish only. A reload or a resume
    // of the same publisher keeps them, so a configuration change cannot retime the pending
    // deadline or silently change what the wait promised; the next external publish reads them
    // again.
    if (external_publish) {
        startup_audio_max_duration_ = config_->get_hls_startup_audio_max_duration(vhost);
        startup_video_timeout_ = config_->get_hls_startup_video_timeout(vhost);
        startup_publish_start_ = srs_time_monotonic();
        startup_stream_url_ = req->get_stream_url();
        // The timer and the publisher run in different coroutines with different context ids. Use
        // the publisher's own id in every alarm of this publish.
        startup_publish_cid_ = _srs_context->get_id().c_str();
    } else if (startup_video_written_ && startup_video_timeout_ > 0 && !muxer_->has_published_segment()) {
        // The wait was previously satisfied only by media in a private temp that this internal
        // restart discarded: the publish still has no listed first segment. Resume the same
        // expectation, so audio after the restart cannot become the first listed entry before a
        // decodable video. A publish that already listed a segment never arms retroactively.
        startup_video_protect_ = true;
        startup_video_written_ = false;
        srs_trace("hls: startup video protection resumed after internal restart, url=%s", startup_stream_url_.c_str());
    }

    // This config item is used in SrsHls, we just log its value here.
    // If enabled, directly turn FLV timestamp to TS DTS.
    // @remark It'll be reloaded automatically, because the origin hub will republish while reloading.
    hls_dts_directly_ = config_->get_vhost_hls_dts_directly(req->vhost_);

    srs_trace("hls: win=%dms, frag=%dms, prefix=%s, path=%s, m3u8=%s, ts=%s, tdr=%.2f, aof=%.2f, floor=%d, clean=%d, waitk=%d, dispose=%dms, dts_directly=%d",
              srsu2msi(hls_window), srsu2msi(hls_fragment), entry_prefix.c_str(), path.c_str(), m3u8_file.c_str(), ts_file.c_str(),
              hls_td_ratio, hls_aof_ratio, ts_floor, cleanup, wait_keyframe, srsu2msi(hls_dispose), hls_dts_directly_);

    return err;
}

srs_error_t SrsHlsController::on_unpublish(bool external_publish)
{
    srs_error_t err = srs_success;

    // A publisher that stops while the protection is still waiting for its first decodable video
    // must not flush the retained audio: that would list the pure-audio first segment the wait is
    // preventing and leak the armed publish's data into the playlist. Drop the unpublished startup
    // audio and the unlisted temp instead; successfully published history is untouched.
    if (startup_video_protect_ && !startup_video_written_) {
        discard_startup_audio();
        startup_audio_active_ = false;
        muxer_->discard_segment();
    } else {
        // A publisher that leaves before the first video media frame still keeps the startup audio it sent:
        // hand it to the ordinary flow so the segment closes with that media, as an audio-only tail does.
        // Only a publication that actually retained startup media uses the scoped pending flush below;
        // an established publication keeps the ordinary failure behavior.
        bool startup_pending = (startup_audio_active_ && startup_audio_bytes_ > 0) || startup_cut_pending_;
        if (startup_audio_active_) {
            if ((err = flush_startup_audio()) != srs_success) {
                return srs_error_wrap(err, "hls: flush startup audio");
            }
            reset_startup_audio_tracking();
            startup_audio_active_ = false;
        }

        if (startup_pending) {
            // The aggregate this publication retained last is the actual tail. It may fail after a partial
            // PES was written, so use the same scoped discard instead of leaving a failed open segment.
            if ((err = flush_pending_startup_audio()) != srs_success) {
                return srs_error_wrap(err, "hls: flush startup audio");
            }
        } else if ((err = muxer_->flush_audio(tsmc_)) != srs_success) {
            // Ending the publication releases any video payload a failed flush left; the audio tail is
            // kept, as before, for a republish of the same stream.
            srs_freep(tsmc_->video_);
            return srs_error_wrap(err, "hls: flush audio");
        }

        if ((err = muxer_->segment_close()) != srs_success) {
            reset_startup_audio();
            return srs_error_wrap(err, "hls: segment close");
        }
    }

    // The publication is over. No startup media may survive it, even when hls_dispose is zero and
    // dispose() will not reach the controller.
    reset_startup_audio();

    if ((err = muxer_->on_unpublish()) != srs_success) {
        return srs_error_wrap(err, "muxer unpublish");
    }

    // The protection of this publication is over only when the publisher itself leaves. A reload or
    // an idle dispose of the same publisher keeps the epoch, so its deadline and logs are not
    // restarted by the internal unpublish/publish cycle.
    if (external_publish) {
        reset_startup_video();
    }

    return err;
}

void SrsHlsController::on_external_disconnect()
{
    // An idle dispose already ran the internal unpublish and closed the temp, so there is no media
    // teardown or muxer dispose left. The external disconnect still owns this publish's epoch: end
    // it, so the periodic cycle cannot later report a first-frame timeout for a publisher that left.
    reset_startup_audio();
    reset_startup_video();
}

void SrsHlsController::use_pending_publish_epoch(srs_utime_t start, std::string cid, srs_utime_t audio_max_duration,
                                                 srs_utime_t video_timeout)
{
    // The accepted publish's settings were pinned when the source took it; its deadline must run
    // from that moment and use those settings, not the later cycle's or a reloaded global config.
    if (start <= 0) {
        return;
    }

    startup_publish_start_ = start;
    if (!cid.empty()) {
        startup_publish_cid_ = cid;
    }
    startup_audio_max_duration_ = audio_max_duration;
    startup_video_timeout_ = video_timeout;
}

// LCOV_EXCL_START
srs_error_t SrsHlsController::on_sequence_header(SrsMediaPacket *msg, SrsFormat *format)
{
    // Audio sequence headers also come through this entry, and SrsFormat keeps the previous video
    // parse on the same object. Only a video packet can establish that this publish expects video;
    // the packet kind and the sequence-header packet type must both agree, and the AVC/HEVC config
    // record must be structurally usable.
    bool video_header = msg && msg->is_video() && format && format->video_ && format->vcodec_ &&
                        format->is_avc_sequence_header() && is_usable_video_config(format);
    if (video_header) {
        std::string identity = video_config_identity(format);
        if (startup_video_protect_ && !startup_video_written_) {
            // A different sequence header while the wait is armed invalidates the retained audio
            // and the unlisted temp written under the old config. Drop them and keep waiting for a
            // decodable keyframe of the new config; a duplicate header changes nothing.
            if (identity != startup_video_config_) {
                startup_video_config_ = identity;
                discard_startup_audio();
                startup_audio_active_ = true;
                if (muxer_->discard_segment()) {
                    reopen_after_discard();
                }
                srs_warn("hls: startup video config changed while waiting, discarded startup data, url=%s",
                         startup_stream_url_.c_str());
            }
        } else if (can_arm_startup_video()) {
            startup_video_config_ = identity;
            arm_startup_video();
        }
    }

    // A video sequence header only marks the segment for the discontinuity; the codec is applied at the first video
    // media frame, so an audio-only segment keeps its audio-only PMT and its audio PCR until video media arrives.
    // TODO: support discontinuity for the same stream
    // currently we reap and insert discontinity when encoder republish,
    // but actually, event when stream is not republish, the
    // sequence header may change, for example,
    // ffmpeg ingest a external rtmp stream and push to srs,
    // when the sequence header changed, the stream is not republish.
    return muxer_->on_sequence_header();
}
// LCOV_EXCL_STOP

srs_error_t SrsHlsController::write_audio(SrsMediaPacket *shared_audio, SrsFormat *format)
{
    srs_error_t err = srs_success;
    SrsParsedAudioPacket *frame = format->audio_;

    // Under startup video protection, only AAC is retained for the first video segment. Another
    // audio codec (MP3 or anything else the source switches to) must not enter HLS while the wait is
    // armed: writing it would either list a pure-audio first entry or change the segment's track
    // set before the video. Drop it and keep waiting; after a decodable video is written, the
    // ordinary codec handling below applies as before. Without protection this is the old path.
    if (startup_video_protect_ && frame->acodec()->id_ != SrsAudioCodecIdAAC) {
        return err;
    }

    // Reset the aac samples counter when DTS jitter.
    if (previous_audio_dts_ > shared_audio->timestamp_) {
        previous_audio_dts_ = shared_audio->timestamp_;
        aac_samples_ = 0;
    }

    // The diff duration in ms between two FLV audio packets.
    int diff = ::abs((int)(shared_audio->timestamp_ - previous_audio_dts_));
    previous_audio_dts_ = shared_audio->timestamp_;

    // Guess the number of samples for each AAC frame, for the DTS clock which keeps the coarse FLV rate.
    // If samples is 1024, the sample-rate is 8000HZ, the diff should be 1024/8000s=128ms.
    // If samples is 1024, the sample-rate is 44100HZ, the diff should be 1024/44100s=23ms.
    // If samples is 2048, the sample-rate is 44100HZ, the diff should be 2048/44100s=46ms.
    int nb_samples_per_frame = 0;
    int guessNumberOfSamples = diff * srs_flv_srates[format->acodec_->sound_rate_] / 1000;
    if (guessNumberOfSamples > 0) {
        if (guessNumberOfSamples < 960) {
            nb_samples_per_frame = 960;
        } else if (guessNumberOfSamples < 1536) {
            nb_samples_per_frame = 1024;
        } else if (guessNumberOfSamples < 3072) {
            nb_samples_per_frame = 2048;
        } else {
            nb_samples_per_frame = 4096;
        }
    }

    // Recalc the DTS by the samples of AAC.
    aac_samples_ += nb_samples_per_frame;
    int64_t dts = 90000 * aac_samples_ / srs_flv_srates[format->acodec_->sound_rate_];

    // If directly turn FLV timestamp, overwrite the guessed DTS.
    // @doc https://github.com/ossrs/srs/issues/1506#issuecomment-562063095
    if (hls_dts_directly_) {
        dts = shared_audio->timestamp_ * 90;
    }

    // Startup retention is AAC-only: a non-AAC prefix takes the ordinary audio-only path. When the
    // codec changes while AAC is retained, hand every retained group and the pending aggregate to
    // the flow under the old AAC codec first, then apply the new codec, so queued AAC keeps the PMT
    // it was decoded with. A frame without media does not change the codec.
    bool frame_has_payload = frame->nb_samples_ > 0;
    if (frame_has_payload && muxer_->latest_acodec() != frame->acodec()->id_ &&
        frame->acodec()->id_ != SrsAudioCodecIdAAC && startup_audio_active_) {
        if ((err = flush_startup_audio()) != srs_success) {
            return srs_error_wrap(err, "hls: flush startup audio");
        }
        if ((err = flush_pending_startup_audio()) != srs_success) {
            return srs_error_wrap(err, "hls: flush startup audio");
        }
        reset_startup_audio_tracking();
        startup_audio_active_ = false;
    }

    // write audio to cache.
    int audio_payload_before = tsmc_->audio_ ? tsmc_->audio_->payload_->length() : 0;
    if ((err = tsmc_->cache_audio(frame, dts)) != srs_success) {
        return srs_error_wrap(err, "hls: cache audio");
    }
    int audio_payload_added = tsmc_->audio_->payload_->length() - audio_payload_before;

    // Refresh the codec only once the frame actually contributed media. A zero-sample AAC frame
    // before the sequence header must not make a later video-only publication advertise an audio
    // track, and must not change the codec of the aggregate it joined.
    if (audio_payload_added > 0 && muxer_->latest_acodec() != frame->acodec()->id_) {
        srs_trace("HLS: Switch audio codec %d(%s) to %d(%s)", muxer_->latest_acodec(), srs_audio_codec_id2str(muxer_->latest_acodec()).c_str(),
                  frame->acodec()->id_, srs_audio_codec_id2str(frame->acodec()->id_).c_str());
        muxer_->set_latest_acodec(frame->acodec()->id_);
    }

    // Record the end of the frame in the cached message. A pure-audio segment finalized before the first video media
    // frame reports this measured end instead of the aggregate start DTS, which may be earlier by a whole aggregate.
    int64_t frame_duration = 0;
    if (frame->acodec()->id_ == SrsAudioCodecIdAAC) {
        // Use the AAC sample rate from the decoded sequence header when it is valid, which is more precise than the
        // coarse FLV rate index, and fall back to the FLV rate only when the header did not provide one.
        int sample_rate = 0;
        if (format->acodec_->aac_sample_rate_ < SrsAAcSampleRateNumbers) {
            sample_rate = srs_aac_srates[format->acodec_->aac_sample_rate_];
        }
        if (sample_rate <= 0) {
            sample_rate = srs_flv_srates[format->acodec_->sound_rate_];
        }

        // Estimate the frame size with the same rate that divides the duration. The DTS clock above keeps its existing
        // FLV-rate estimate, but the measured end must not mix a FLV-rate frame size with a decoded-rate duration:
        // 8kHz AAC carried with an FLV 44.1k tag and 128ms packets is 1024 samples/128ms, not 4096/512ms.
        // Widen the multiplication: 96kHz with a 23s gap is 2.208e9, beyond the range of a signed int.
        int end_samples_per_frame = 0;
        int64_t end_guess = (int64_t)diff * sample_rate / 1000;
        if (end_guess > 0) {
            if (end_guess < 960) {
                end_samples_per_frame = 960;
            } else if (end_guess < 1536) {
                end_samples_per_frame = 1024;
            } else if (end_guess < 3072) {
                end_samples_per_frame = 2048;
            } else {
                end_samples_per_frame = 4096;
            }
        }
        if (sample_rate > 0 && end_samples_per_frame > 0) {
            frame_duration = 90000LL * end_samples_per_frame / sample_rate;
        }
    }
    tsmc_->audio_->end_dts_ = dts + frame_duration;

    // Retain the startup audio of this publish until the first video media frame or the bound. While it
    // stays within the bound it is not written, so the segment can adopt the actual video codec and
    // start with both tracks when the first video frame arrives. Complete aggregates are detached by
    // the same rule the ordinary audio-only flow uses to flush them, preserving the grouping and the
    // packet order. When the bound is reached first, the audio is handed to the ordinary flow. Only AAC is
    // retained; any other codec uses the ordinary audio-only path.
    if (startup_audio_active_ && frame->acodec()->id_ == SrsAudioCodecIdAAC) {
        // Track each frame's start and end, not only the cached aggregate's first DTS, so duplicate,
        // backward or invalid timestamps still count toward the bound.
        int64_t frame_end_dts = dts + frame_duration;
        if (dts < startup_audio_min_dts_) {
            startup_audio_min_dts_ = dts;
        }
        if (frame_end_dts > startup_audio_max_dts_) {
            startup_audio_max_dts_ = frame_end_dts;
        }
        startup_audio_bytes_ += audio_payload_added;

        // With startup protection, the retained audio is a sliding window. It never reaches the
        // ordinary flow, so no pure-audio segment is published and the old pure-audio cut is not
        // triggered. Completed aggregates keep the existing grouping; over either bound, the oldest
        // audio is evicted, including the pending aggregate when it alone exceeds the caps.
        if (startup_video_protect_) {
            bool dropped_empty = false;
            if (!muxer_->pure_audio() || !tsmc_->audio_ ||
                dts - tsmc_->audio_->start_pts_ >= SRS_CONSTS_HLS_PURE_AUDIO_AGGREGATE) {
                if (tsmc_->audio_) {
                    // An aggregate without payload (zero-sample frames or a bad DTS) is a no-op
                    // for the muxer. Do not retain it, or consecutive such frames accumulate
                    // empty messages that later flush and eviction have to churn through.
                    if (tsmc_->audio_->payload_ && tsmc_->audio_->payload_->length() > 0) {
                        startup_audio_.push_back(tsmc_->audio_);
                    } else {
                        srs_freep(tsmc_->audio_);
                        dropped_empty = true;
                    }
                    tsmc_->set_audio(NULL);
                }
            }

            // The still-cached aggregate belongs to the same protection buffer. Free it too while
            // it holds no payload, so the next frame starts from a clean message.
            if (tsmc_->audio_ && (!tsmc_->audio_->payload_ || tsmc_->audio_->payload_->length() <= 0)) {
                srs_freep(tsmc_->audio_);
                dropped_empty = true;
            }

            if (dropped_empty) {
                recompute_startup_audio_tracking();
            }

            evict_startup_audio();
            return err;
        }

        // While the media is retained, still apply the ordinary per-frame duration check with the
        // current aggregate's first DTS. The ordinary flow would cut before this aggregate's followers
        // arrive, leaving a one-frame aggregate in the new segment, so stop retaining at that exact
        // frame instead of replaying completed groups through a separate approximation.
        int64_t aggregate_start = tsmc_->audio_->dts_;
        muxer_->update_duration(aggregate_start);
        bool ordinary_cut = muxer_->is_segment_absolutely_overflow();

        if (!muxer_->pure_audio() || !tsmc_->audio_ ||
            dts - tsmc_->audio_->start_pts_ >= SRS_CONSTS_HLS_PURE_AUDIO_AGGREGATE) {
            if (tsmc_->audio_) {
                startup_audio_.push_back(tsmc_->audio_);
                tsmc_->set_audio(NULL);
            }
        }

        if (!ordinary_cut && !is_startup_audio_over_bound()) {
            return err;
        }

        srs_trace("hls: startup audio released, groups=%d, bytes=%d, ordinary_cut=%d",
                  (int)startup_audio_.size(), (int)startup_audio_bytes_, ordinary_cut ? 1 : 0);
        // Earlier completed groups are written in order without another rollover. The real pending
        // tail then reaches the ordinary code below, which cuts at the same point as an unretained
        // stream and flushes the one-frame aggregate into the new segment.
        if ((err = flush_startup_audio()) != srs_success) {
            return srs_error_wrap(err, "hls: flush startup audio");
        }
        reset_startup_audio_tracking();
        startup_audio_active_ = false;
        // The pending tail below is still the startup audio. Its first ordinary cut may write into
        // a new temp after reaping, so keep the scoped discard armed until that cut completes. If the
        // group release also detached the last aggregate there is no tail and nothing to guard.
        startup_cut_pending_ = tsmc_->audio_ != NULL && tsmc_->audio_->payload_ &&
                               tsmc_->audio_->payload_->length() > 0;
    }

    // First, update the duration of the segment, as we might reap the segment. The duration should
    // cover from the first frame to the last frame.
    if (tsmc_->audio_) {
        muxer_->update_duration(tsmc_->audio_->dts_);
    }

    // reap when current source is pure audio.
    // it maybe changed when stream info changed,
    // for example, pure audio when start, audio/video when publishing,
    // pure audio again for audio disabled.
    // so we reap event when the audio incoming when segment overflow.
    // we use absolutely overflow of segment to make jwplayer/ffplay happy
    if (tsmc_->audio_ && muxer_->is_segment_absolutely_overflow()) {
        if ((err = reap_segment()) != srs_success) {
            srs_error_t cause = srs_error_wrap(err, "hls: reap segment");
            // The reap may have published the previous entry and then failed while writing the
            // startup tail into the new temp. Discard only that temp and the pending tail; the
            // already published entries stay.
            if (startup_cut_pending_) {
                discard_startup_media();
            }
            return cause;
        }
        startup_cut_pending_ = false;
    }

    // for pure audio, aggregate some frame to one.
    // TODO: FIXME: Check whether it's necessary.
    if (muxer_->pure_audio() && tsmc_->audio_) {
        if (dts - tsmc_->audio_->start_pts_ < SRS_CONSTS_HLS_PURE_AUDIO_AGGREGATE) {
            return err;
        }
    }

    // directly write the audio frame by frame to ts,
    // it's ok for the hls overload, or maybe cause the audio corrupt,
    // which introduced by aggregate the audios to a big one.
    // @see https://github.com/ossrs/srs/issues/512
    bool cut_writing_tail = startup_cut_pending_ && tsmc_->audio_ != NULL;
    if ((err = muxer_->flush_audio(tsmc_)) != srs_success) {
        srs_error_t cause = srs_error_wrap(err, "hls: flush audio");
        if (cut_writing_tail) {
            discard_startup_media();
        }
        return cause;
    }
    if (cut_writing_tail) {
        startup_cut_pending_ = false;
    }

    return err;
}

srs_error_t SrsHlsController::write_video(SrsMediaPacket *shared_video, SrsFormat *format)
{
    srs_error_t err = srs_success;
    SrsParsedVideoPacket *frame = format->video_;
    int64_t dts = shared_video->timestamp_ * 90;

    // A keyframe may arrive after the exact monotonic deadline but before the periodic cycle runs.
    // Observe the deadline here first, so this publish is still classified and logged as a timeout
    // followed by a recovery, and the unpublished startup data is cleared exactly as the cycle path
    // does. Otherwise the late frame would look like an ordinary on-time startup.
    if (startup_video_protect_ && !startup_video_written_) {
        check_startup_video_deadline();
    }

    // Under startup protection, wait for a real decode entry before writing any video. Frames that
    // only carry the FLV keyframe flag, a config header or no media payload are dropped, so the first
    // listed segment of this publish starts with decodable video and a correct PMT/PCR.
    bool startup_waiting = startup_video_protect_ && !startup_video_written_;
    if (startup_waiting) {
        // The first frame must be written with the decoder configuration this wait approved. A
        // malformed replacement sequence header can update the live SrsFormat without passing
        // on_sequence_header's usable check, so a correctly tagged keyframe must not unlock the
        // gate and write an invalid config. A later usable, matching config ends the wait normally.
        if (!is_usable_video_config(format) || video_config_identity(format) != startup_video_config_) {
            return err;
        }
        if (!is_startup_video_frame(frame, format)) {
            return err;
        }
    }
    if (startup_waiting) {
        // A failed earlier first-video write may have discarded and closed the temp segment while
        // the wait continues. Reopen a fresh one before this valid keyframe, so the flush below
        // writes real media instead of reporting success against no segment.
        if (!muxer_->is_segment_open()) {
            if ((err = muxer_->segment_open()) != srs_success) {
                return srs_error_wrap(err, "hls: reopen segment for startup video");
            }
        }

        // Use the actual keyframe media time to keep only the audio near it, preserving timestamps
        // and order, before the retained prefix is written into the first video segment.
        trim_startup_audio_for_video(dts);
    }

    // Whether this is the first video media frame before any video codec was applied in this publish, so the cached
    // audio is the startup prefix of the segment that is about to carry video.
    bool startup_audio_prefix = muxer_->pure_audio();
    bool startup_audio_written = false;

    // A first video frame can arrive after the bound, for example after a timestamp gap with no audio
    // in between. The media span would then include that gap, so release all retained startup audio to
    // the ordinary flow before the codec is applied: the audio keeps its own entry and timestamps, and
    // the video starts a new entry, as for any late video. This path is superseded by the protection,
    // which trims and evicts audio instead of publishing a pure-audio first segment.
    if (!startup_video_protect_ && startup_audio_active_ && is_startup_audio_over_bound_at(dts)) {
        srs_trace("hls: startup audio over bound at video dts=%" PRId64 ", flush %d groups", dts, (int)startup_audio_.size());
        if ((err = flush_startup_audio()) != srs_success) {
            return srs_error_wrap(err, "hls: flush startup audio");
        }
        // Write the aggregate still being cached into the same audio-only entry, in order. The
        // ordinary per-frame check already applied any cut that was due before this video arrived.
        if ((err = flush_pending_startup_audio()) != srs_success) {
            return srs_error_wrap(err, "hls: flush startup audio");
        }
        reset_startup_audio_tracking();
        startup_audio_active_ = false;
    }

    // Apply the codec at the first video media frame, before the frame is cached, so an audio-only segment written
    // before it is finalized and the new segment's initial PMT advertises the real codec. When no audio was written
    // yet because it is still retained, this keeps the current segment and its first PMT commands both tracks.
    if (muxer_->latest_vcodec() != frame->vcodec()->id_) {
        srs_trace("HLS: Switch video codec %d(%s) to %d(%s)", muxer_->latest_vcodec(), srs_video_codec_id2str(muxer_->latest_vcodec()).c_str(),
                  frame->vcodec()->id_, srs_video_codec_id2str(frame->vcodec()->id_).c_str());
        if ((err = muxer_->update_video_codec(frame->vcodec()->id_)) != srs_success) {
            return srs_error_wrap(err, "hls: update video codec");
        }
    }

    // The startup audio retained before the first video media frame belongs to this segment. Write it
    // now that the codec is applied, so the segment's first PMT declares both tracks and the audio
    // precedes the first frame. This is empty when the bound was already reached and the audio was
    // handed to the ordinary flow.
    if (startup_audio_active_) {
        size_t retained = startup_audio_.size();
        // This is the merge into the first video segment. Any cut the ordinary flow would have made
        // was already applied while retaining, so the bounded prefix is written into this one segment.
        if ((err = flush_startup_audio()) != srs_success) {
            return srs_error_wrap(err, "hls: flush startup audio");
        }
        reset_startup_audio_tracking();
        startup_audio_active_ = false;
        if (retained > 0) {
            startup_audio_written = true;
        }
    }

    // The startup audio cached before the first video media frame belongs to the segment that will carry that frame.
    // Write it first, so the segment spans the audio's earlier timestamp. Otherwise, if the publisher leaves right
    // after the first frame, the unpublish flush lowers the segment start to the audio timestamp after the video was
    // written, which zeroes its duration and drops the entry with both the startup AAC and the first frame. Only the
    // startup prefix is reordered; established video keeps its existing interleaving.
    if (startup_audio_prefix && tsmc_->audio_ && tsmc_->audio_->dts_ <= dts) {
        // This flush may fail after partially writing its PES, so it needs the same scoped discard as
        // the retained groups: never leave the failed temp as the segment the video is about to use.
        if ((err = flush_pending_startup_audio()) != srs_success) {
            return srs_error_wrap(err, "hls: flush startup audio");
        }
        startup_audio_written = true;
    }

    // The merged first entry carries the startup AAC and the first video frame even when the previous
    // published entry was not audio-only. Mark it as a startup video segment, so the measured AAC span
    // and the short-segment keep rule protect the entry, as they do after an audio-only prelude.
    if (startup_audio_prefix && startup_audio_written) {
        muxer_->mark_startup_video();
    }

    // write video to cache.
    if ((err = tsmc_->cache_video(frame, dts)) != srs_success) {
        return srs_error_wrap(err, "hls: cache video");
    }

    // First, update the duration of the segment, as we might reap the segment. The duration should
    // cover from the first frame to the last frame.
    muxer_->update_duration(tsmc_->video_->dts_);

    // When segment overflow, reap if possible. The startup audio and the first video frame must not be separated by
    // the reap: closing the segment between them would publish an entry that advertises the video PID without any
    // video PES or PCR, with the track-change marker on that entry. The next video frame reaps normally when the
    // segment is over the threshold then.
    if (!startup_audio_written && muxer_->is_segment_overflow()) {
        // do reap ts if any of:
        //      a. wait keyframe and got keyframe.
        //      b. always reap when not wait keyframe.
        if (!muxer_->wait_keyframe() || frame->frame_type_ == SrsVideoAvcFrameTypeKeyFrame) {
            // reap the segment, which will also flush the video.
            if ((err = reap_segment()) != srs_success) {
                return srs_error_wrap(err, "hls: reap segment");
            }
        }
    }

    // flush video when got one
    if ((err = muxer_->flush_video(tsmc_)) != srs_success) {
        // A failed first-video write may have left a partial segment and the NAL payload cached. The
        // stream cannot use this segment; discard it and the payload so the end of the publication or
        // a republish never publishes the partial file or reuses the frame.
        if (startup_audio_prefix) {
            srs_error_t cause = srs_error_wrap(err, "hls: flush video");
            discard_startup_media();
            return cause;
        }
        return srs_error_wrap(err, "hls: flush video");
    }

    // The first decodable video is now actually written. End the wait so the following audio and
    // video use the ordinary flow, and log the recovery of a publication that timed out earlier
    // with the media time of the first frame. The muxer reports success without freeing the cache
    // when no segment is open, so require both a freed cache and a real video write, otherwise a
    // later keyframe retries cleanly instead of being marked ready against a closed writer.
    if (startup_waiting && tsmc_->video_ == NULL && muxer_->has_written_video()) {
        startup_video_written_ = true;
        startup_video_protect_ = false;

        if (startup_video_timed_out_) {
            srs_warn("hls: startup video recovered after timeout, url=%s, cid=%s, waited=%dms, first_frame=%dms",
                     startup_stream_url_.c_str(), startup_publish_cid_.c_str(),
                     srsu2msi(srs_time_monotonic() - startup_publish_start_), (int)(dts / 90));
        } else {
            srs_trace("hls: startup video ready, url=%s, cid=%s, waited=%dms, first_frame=%dms",
                      startup_stream_url_.c_str(), startup_publish_cid_.c_str(),
                      srsu2msi(srs_time_monotonic() - startup_publish_start_), (int)(dts / 90));
        }

        startup_video_timed_out_ = false;
    }

    return err;
}

srs_error_t SrsHlsController::reap_segment()
{
    srs_error_t err = srs_success;

    // TODO: flush audio before or after segment?
    // TODO: fresh segment begin with audio or video?

    // close current ts.
    if ((err = muxer_->segment_close()) != srs_success) {
        // When close segment error, we must reopen it for next packet to write.
        srs_error_t r0 = muxer_->segment_open();
        if (r0 != srs_success) {
            srs_warn("close segment err %s", srs_error_desc(r0).c_str());
            srs_freep(r0);
        }

        return srs_error_wrap(err, "hls: segment close");
    }

    // open new ts.
    if ((err = muxer_->segment_open()) != srs_success) {
        return srs_error_wrap(err, "hls: segment open");
    }

    // segment open, flush video first.
    if ((err = muxer_->flush_video(tsmc_)) != srs_success) {
        srs_error_t cause = srs_error_wrap(err, "hls: flush video");
        // The startup tail has not been written into the new segment yet. If it is armed, the failed
        // new temp and the retained tail are discarded together, keeping the entry just published.
        if (startup_cut_pending_) discard_startup_media();
        return cause;
    }

    // segment open, flush the audio.
    // @see: ngx_rtmp_hls_open_fragment
    /* start fragment with audio to make iPhone happy */
    if (startup_cut_pending_) {
        // This reap may carry the retained startup tail: write_video reaps when its DTS is earlier
        // than the cached AAC, without going through the first-video pending flush. Let the shared
        // helper clear the armed guard on success and discard the new temp plus the tail if the tail
        // PES write actually failed.
        if ((err = flush_pending_startup_audio()) != srs_success) {
            return err;
        }
    } else if ((err = muxer_->flush_audio(tsmc_)) != srs_success) {
        return srs_error_wrap(err, "hls: flush audio");
    }

    return err;
}

SrsHlsMp4Controller::SrsHlsMp4Controller()
{
    has_video_sh_ = false;
    has_audio_sh_ = false;

    video_track_id_ = 1;
    audio_track_id_ = 2;

    audio_dts_ = 0;
    video_dts_ = 0;

    req_ = NULL;
    muxer_ = new SrsHlsFmp4Muxer();

    config_ = _srs_config;
}

SrsHlsMp4Controller::~SrsHlsMp4Controller()
{
    srs_freep(muxer_);

    config_ = NULL;
}

// CRITICAL: This method is called AFTER the source has been added to the source pool
// in the fetch_or_create pattern (see PR 4449).
//
// IMPORTANT: All field initialization in this method MUST NOT cause coroutine context switches.
// This prevents the race condition where multiple coroutines could create duplicate sources
// for the same stream when context switches occurred during initialization.
srs_error_t SrsHlsMp4Controller::initialize()
{
    srs_error_t err = srs_success;
    if ((err = muxer_->initialize(video_track_id_, audio_track_id_)) != srs_success) {
        return srs_error_wrap(err, "initialize SrsHlsFmp4Muxer");
    }

    return err;
}

void SrsHlsMp4Controller::dispose()
{
    muxer_->dispose();
}

srs_error_t SrsHlsMp4Controller::cycle()
{
    // The startup video deadline is a TS HLS behavior; fMP4 keeps its existing policy.
    return srs_success;
}

srs_error_t SrsHlsMp4Controller::on_publish(ISrsRequest *req, bool external_publish)
{
    srs_error_t err = srs_success;

    req_ = req;
    std::string vhost = req->vhost_;
    std::string stream = req->stream_;
    std::string app = req->app_;

    // get the hls m3u8 ts list entry prefix config
    std::string entry_prefix = config_->get_hls_entry_prefix(vhost);
    // get the hls path config
    std::string path = config_->get_hls_path(vhost);
    std::string m3u8_file = config_->get_hls_m3u8_file(vhost);
    std::string ts_file = config_->get_hls_ts_file(vhost);

    if ((err = muxer_->on_publish(req)) != srs_success) {
        return srs_error_wrap(err, "muxer publish");
    }

    if ((err = muxer_->update_config(req)) != srs_success) {
        return srs_error_wrap(err, "hls: update config");
    }

    return err;
}

srs_error_t SrsHlsMp4Controller::on_unpublish(bool external_publish)
{
    srs_error_t err = srs_success;
    req_ = NULL;

    uint64_t last_dts = srs_max(audio_dts_, video_dts_);
    if ((err = muxer_->segment_close(last_dts)) != srs_success) {
         return srs_error_wrap(err, "hls: segment close");
    }

    if ((err = muxer_->on_unpublish()) != srs_success) {
        return srs_error_wrap(err, "muxer unpublish");
    }

    return err;
}

void SrsHlsMp4Controller::on_external_disconnect()
{
    // fMP4 has no startup video epoch or deadline to release.
}

srs_error_t SrsHlsMp4Controller::write_audio(SrsMediaPacket *shared_audio, SrsFormat *format)
{
    srs_error_t err = srs_success;
    SrsParsedAudioPacket *frame = format->audio_;

    // Ignore audio sequence header
    if (format->is_aac_sequence_header() || format->is_mp3_sequence_header()) {
        return err;
    }

    // Refresh the codec ASAP.
    if (muxer_->latest_acodec() != frame->acodec()->id_) {
        srs_trace("HLS: Switch audio codec %d(%s) to %d(%s)", muxer_->latest_acodec(), srs_audio_codec_id2str(muxer_->latest_acodec()).c_str(),
                  frame->acodec()->id_, srs_audio_codec_id2str(frame->acodec()->id_).c_str());
        muxer_->set_latest_acodec(frame->acodec()->id_);
    }

    audio_dts_ = shared_audio->timestamp_;

    if ((err = muxer_->write_audio(shared_audio, format)) != srs_success) {
        return srs_error_wrap(err, "write audio");
    }

    return err;
}

srs_error_t SrsHlsMp4Controller::write_video(SrsMediaPacket *shared_video, SrsFormat *format)
{
    srs_error_t err = srs_success;
    SrsParsedVideoPacket *frame = format->video_;

    // Refresh the codec ASAP.
    if (muxer_->latest_vcodec() != frame->vcodec()->id_) {
        srs_trace("HLS: Switch video codec %d(%s) to %d(%s)", muxer_->latest_vcodec(), srs_video_codec_id2str(muxer_->latest_vcodec()).c_str(),
                  frame->vcodec()->id_, srs_video_codec_id2str(frame->vcodec()->id_).c_str());
        muxer_->set_latest_vcodec(frame->vcodec()->id_);
    }

    video_dts_ = shared_video->timestamp_;

    if ((err = muxer_->write_video(shared_video, format)) != srs_success) {
        return srs_error_wrap(err, "write video");
    }

    return err;
}

srs_error_t SrsHlsMp4Controller::on_sequence_header(SrsMediaPacket *msg, SrsFormat *format)
{
    srs_error_t err = srs_success;

    if (req_ == NULL) {
        return srs_error_new(ERROR_HLS_NO_STREAM, "no req yet");
    }

    if (msg->is_video()) {
        has_video_sh_ = true;
    }

    // MP3 has no sequence header: its first frame stands for one, with no AAC extra data.
    if (msg->is_audio()) {
        if (format->acodec_->id_ == SrsAudioCodecIdAAC && format->acodec_->aac_extra_data_.size() == 0) {
            srs_trace("the audio codec's aac extra data is empty");
            return err;
        }

        has_audio_sh_ = true;
    }

    if ((err = muxer_->write_init_mp4(format, has_video_sh_, has_audio_sh_)) != srs_success) {
        return srs_error_wrap(err, "write init mp4");
    }

    if ((err = muxer_->on_sequence_header()) != srs_success) {
        return srs_error_wrap(err, "on sequence header");
    }

    return err;
}

int SrsHlsMp4Controller::sequence_no()
{
    return muxer_->sequence_no();
}

std::string SrsHlsMp4Controller::ts_url()
{
    return muxer_->m4s_url();
}

srs_utime_t SrsHlsMp4Controller::duration()
{
    return muxer_->duration();
}

int SrsHlsMp4Controller::deviation()
{
    return muxer_->deviation();
}

ISrsHls::ISrsHls()
{
}

ISrsHls::~ISrsHls()
{
}

SrsHls::SrsHls()
{
    req_ = NULL;
    hub_ = NULL;

    enabled_ = false;
    disposable_ = false;
    unpublishing_ = false;
    suspended_ = false;
    external_disconnect_ = false;
    external_disconnect_pending_ = false;
    pending_publish_ = false;
    pending_publish_start_ = 0;
    pending_publish_cid_ = "";
    pending_publish_audio_max_duration_ = 0;
    pending_publish_video_timeout_ = 0;
    disposing_ = false;
    async_reload_ = reloading_ = false;
    last_update_time_ = 0;

    jitter_ = new SrsRtmpJitter();
    // TODO: replace NULL by a dummy ISrsHlsController
    controller_ = NULL;

    pprint_ = SrsPithyPrint::create_hls();

    config_ = _srs_config;
}

SrsHls::~SrsHls()
{
    srs_freep(jitter_);
    srs_freep(controller_);
    srs_freep(pprint_);

    config_ = NULL;
}

void SrsHls::async_reload()
{
    async_reload_ = true;
}

srs_error_t SrsHls::reload()
{
    srs_error_t err = srs_success;

    // Ignore if not active.
    if (!enabled_)
        return err;

    int reloading = 0, reloaded = 0, refreshed = 0;
    err = do_reload(&reloading, &reloaded, &refreshed);
    srs_trace("async reload hls %s, reloading=%d, reloaded=%d, refreshed=%d",
              req_->get_stream_url().c_str(), reloading, reloaded, refreshed);

    return err;
}

srs_error_t SrsHls::do_reload(int *reloading, int *reloaded, int *refreshed)
{
    srs_error_t err = srs_success;

    if (!async_reload_ || reloading_)
        return err;
    reloading_ = true;
    *reloading = 1;

    unpublish_controller(false);

    // A true disconnect and a new publish may have interleaved with that internal teardown: the
    // source accepts the new publisher as soon as its predecessor's unpublish completed. Do not
    // publish the old epoch again for the publisher that left. Start the accepted new publisher
    // with its own fresh epoch, or leave HLS off when there is none.
    if (pending_publish_ || external_disconnect_) {
        reloading_ = false;
        async_reload_ = false;

        if (pending_publish_ && (err = start_pending_publish()) != srs_success) {
            return srs_error_wrap(err, "hls pending publish failed");
        }

        *reloaded = 1;
        *refreshed = 1;
        return err;
    }

    if ((err = publish_controller(false)) != srs_success) {
        return srs_error_wrap(err, "hls publish failed");
    }
    *reloaded = 1;

    // Before feed the sequence header, must reset the reloading.
    reloading_ = false;
    async_reload_ = false;

    // After reloading, we must request the sequence header again.
    if ((err = hub_->on_hls_request_sh()) != srs_success) {
        return srs_error_wrap(err, "hls request sh");
    }
    *refreshed = 1;

    return err;
}

// LCOV_EXCL_START
void SrsHls::dispose()
{
    // Call on_unpublish only if still enabled to avoid duplicate calls. This dispose may be the
    // idle dispose of a publisher that is still live, so it must not end the publish epoch: the
    // same publisher's next media resumes the HLS with its pinned startup settings.
    if (enabled_) {
        unpublish_controller(false);
    }

    // Ignore when hls_dispose disabled.
    // @see https://github.com/ossrs/srs/issues/865
    srs_utime_t hls_dispose = config_->get_hls_dispose(req_->vhost_);
    if (!hls_dispose) {
        return;
    }

    // Always dispose files when hls_dispose timeout occurs, even if already unpublished.
    // A pending new publish must not start while the old muxer is being disposed, but it also must
    // not block here: its first media starts it after this disposal returns.
    bool restoring = disposing_;
    disposing_ = true;
    controller_->dispose();
    disposing_ = restoring;
}
// LCOV_EXCL_STOP

srs_error_t SrsHls::cycle()
{
    srs_error_t err = srs_success;

    if (last_update_time_ <= 0) {
        last_update_time_ = srs_time_now_cached();
    }

    if (!req_) {
        return err;
    }

    // When unpublishing, we must wait for it done.
    if (unpublishing_)
        return err;

    // The old idle teardown or disposal has released the controller. Start the accepted publisher
    // now, even when it sent no further media, so replaying its cached sequence headers arms the
    // first-frame deadline and this periodic work can enforce it. A reload or another teardown still
    // owning the controller leaves the pending start to its own completion.
    //
    // The source already accepted this publisher, so a failure here must not abort the periodic
    // cycle: the hourglass that drives every source would stop its own deadlines and cleanup. Report
    // the failure once and continue this cycle for all other streams.
    if (pending_publish_ && (err = start_pending_publish()) != srs_success) {
        srs_warn("hls: ignore start pending publish failed %s", srs_error_desc(err).c_str());
        srs_freep(err);
        err = srs_success;
    }

    // Regular periodic work of the controller, such as the startup video deadline, must run even
    // when hls_dispose is disabled, when the HLS is suspended by an idle dispose, and while a
    // reload is pending with no media to drive it. The deadline belongs to the external publish,
    // so none of those internal states may pause it. It never waits or blocks distribution.
    if (controller_ && (err = controller_->cycle()) != srs_success) {
        return srs_error_wrap(err, "hls: cycle");
    }

    // When reloading, we must wait for it done.
    if (async_reload_)
        return err;

    // If not unpublishing and not reloading, try to dispose HLS stream.
    srs_utime_t hls_dispose = config_->get_hls_dispose(req_->vhost_);
    if (hls_dispose <= 0) {
        return err;
    }
    if (srs_time_now_cached() - last_update_time_ <= hls_dispose) {
        return err;
    }
    last_update_time_ = srs_time_now_cached();

    if (!disposable_) {
        return err;
    }
    disposable_ = false;

    srs_trace("hls cycle to dispose hls %s, timeout=%dms", req_->get_stream_url().c_str(), hls_dispose);
    bool publishing = enabled_;
    dispose();

    // An idle publisher is still published, so suspend HLS for its next media to resume it. A true
    // external disconnect may have interleaved with the internal dispose above; that publisher is
    // gone and must not be suspended for a resume that can never happen.
    suspended_ = publishing && !external_disconnect_;

    return err;
}

srs_error_t SrsHls::resume()
{
    srs_error_t err = srs_success;

    suspended_ = false;
    srs_trace("hls resume %s, media after the dispose", req_->get_stream_url().c_str());

    if ((err = publish_controller(false)) != srs_success) {
        return srs_error_wrap(err, "hls publish");
    }

    // The sequence headers came before the dispose, so feed them again.
    if ((err = hub_->on_hls_request_sh()) != srs_success) {
        return srs_error_wrap(err, "hls request sh");
    }

    return err;
}

srs_error_t SrsHls::start_pending_publish()
{
    srs_error_t err = srs_success;

    // The source already accepted this publisher when the old one left; wait until the old
    // epoch's teardown and muxer disposal have returned before starting anything against HLS.
    if (!pending_publish_ || enabled_ || unpublishing_ || disposing_ || external_disconnect_pending_) {
        return err;
    }

    // Consume it before publish, so media replayed for the sequence headers cannot start a second
    // epoch. Keep the start, context id and startup settings recorded at acceptance: this epoch
    // belongs to that publish even when an idle cycle starts it after a config reload.
    pending_publish_ = false;
    srs_utime_t publish_start = pending_publish_start_;
    std::string publish_cid = pending_publish_cid_;
    srs_utime_t audio_max_duration = pending_publish_audio_max_duration_;
    srs_utime_t video_timeout = pending_publish_video_timeout_;
    pending_publish_start_ = 0;
    pending_publish_cid_ = "";
    pending_publish_audio_max_duration_ = 0;
    pending_publish_video_timeout_ = 0;

    // This is a true new external publish, not the reload or resume of the publisher that left.
    if ((err = publish_controller(true)) != srs_success) {
        return srs_error_wrap(err, "hls: start pending publish");
    }

    // publish_controller declines when HLS is disabled for this vhost; there is nothing to feed.
    if (!enabled_) {
        return err;
    }

    // publish_controller stamps the epoch with the moment it ran and reads the current config;
    // restore the accepted publisher's own start, id and settings before its cached sequence header
    // arms the timed protection.
    if (controller_) {
        controller_->use_pending_publish_epoch(publish_start, publish_cid, audio_max_duration, video_timeout);
    }

    // The new publisher may have sent its sequence header while the old teardown still owned HLS,
    // where the media was dropped. Replay the cached headers of this publisher for its fresh
    // epoch, exactly as a resume feeds them for the same publisher.
    if (hub_ && (err = hub_->on_hls_request_sh()) != srs_success) {
        return srs_error_wrap(err, "hls: pending request sh");
    }

    return err;
}

srs_utime_t SrsHls::cleanup_delay()
{
    // We use larger timeout to cleanup the HLS, after disposed it if required.
    return config_->get_hls_dispose(req_->vhost_) * 1.1;
}

// CRITICAL: This method is called AFTER the source has been added to the source pool
// in the fetch_or_create pattern (see PR 4449).
//
// IMPORTANT: All field initialization in this method MUST NOT cause coroutine context switches.
// This prevents the race condition where multiple coroutines could create duplicate sources
// for the same stream when context switches occurred during initialization.
srs_error_t SrsHls::initialize(ISrsOriginHub *h, ISrsRequest *r)
{
    srs_error_t err = srs_success;

    hub_ = h;
    req_ = r;

    bool is_fmp4_enabled = config_->get_hls_use_fmp4(r->vhost_);

    if (!controller_) {
        if (is_fmp4_enabled) {
            controller_ = new SrsHlsMp4Controller();
        } else {
            controller_ = new SrsHlsController();
        }
    }

    if ((err = controller_->initialize()) != srs_success) {
        return srs_error_wrap(err, "controller initialize");
    }

    return err;
}

srs_error_t SrsHls::on_publish()
{
    return publish_controller(true);
}

srs_error_t SrsHls::publish_controller(bool external_publish)
{
    srs_error_t err = srs_success;

    // update the hls time, for hls_dispose.
    last_update_time_ = srs_time_now_cached();
    suspended_ = false;

    // A true external publish can be accepted by the source while the old publisher's internal
    // teardown or muxer disposal still owns the controller. It must not start here, and must not
    // touch the epoch that the in-flight teardown still owns. Record it, return success so the
    // shared source publish is not blocked, and start it after that work returns.
    if (external_publish && (unpublishing_ || disposing_)) {
        pending_publish_ = true;
        pending_publish_start_ = srs_time_monotonic();
        pending_publish_cid_ = _srs_context->get_id().c_str();
        // Pin the startup settings with the epoch, not when the later cycle starts it, so a config
        // reload during the handoff cannot change what this accepted publish promised.
        pending_publish_audio_max_duration_ = config_->get_hls_startup_audio_max_duration(req_->vhost_);
        pending_publish_video_timeout_ = config_->get_hls_startup_video_timeout(req_->vhost_);
        return err;
    }

    // support multiple publish.
    if (enabled_) {
        return err;
    }

    // An internal publish resumes the epoch of the publisher that is still here. When that publisher
    // left, or a new one waits for its own epoch, there is no old epoch to resume.
    if (!external_publish && (external_disconnect_ || pending_publish_)) {
        return err;
    }

    // A true external publish starts a new epoch. An internal reload or resume keeps the state of
    // the same publisher. Do this only after the duplicate-publish check, so a publish that cannot
    // start cannot forget a disconnect still owned by an in-flight teardown.
    if (external_publish) {
        external_disconnect_ = false;
        external_disconnect_pending_ = false;
    }

    if (!config_->get_hls_enabled(req_->vhost_)) {
        return err;
    }

    if ((err = controller_->on_publish(req_, external_publish)) != srs_success) {
        return srs_error_wrap(err, "hls: on publish");
    }

    // if enabled, open the muxer.
    enabled_ = true;
    // Reset the unpublishing state.
    unpublishing_ = false;

    // ok, the hls can be dispose, or need to be dispose.
    disposable_ = true;

    return err;
}

void SrsHls::on_unpublish()
{
    unpublish_controller(true);
}

void SrsHls::unpublish_controller(bool external_publish)
{
    srs_error_t err = srs_success;

    // The stream is unpublished, so no media resumes a suspended HLS.
    suspended_ = false;

    // An accepted new publisher can leave before its fresh epoch starts. Its publish did not create
    // an epoch, so only forget it: do not tear the old epoch down again, replay the old sequence
    // headers, or resume it.
    if (external_publish && pending_publish_) {
        pending_publish_ = false;
        pending_publish_start_ = 0;
        pending_publish_cid_ = "";
        pending_publish_audio_max_duration_ = 0;
        pending_publish_video_timeout_ = 0;
        return;
    }

    // A true external disconnect can arrive while the internal idle dispose is yielding inside
    // on_unpublish(false), in the async worker stop/join. Record it before returning: the in-flight
    // teardown owns the controller and releases the epoch once it has stopped and joined, so this
    // caller must not stop the worker again or wait for the shared source.
    if (external_publish && !external_disconnect_) {
        external_disconnect_ = true;
        external_disconnect_pending_ = true;
    }

    // support multiple unpublish.
    if (unpublishing_)
        return;

    // An idle dispose suspends the HLS and sets enabled_ false, but this publisher and its
    // controller still own the publish epoch. A true external disconnect must end that epoch even
    // now, without repeating the teardown the idle dispose already did or disposing the muxer
    // again. An internal unpublish keeps the epoch as before.
    if (!enabled_) {
        if (external_disconnect_pending_ && controller_) {
            external_disconnect_pending_ = false;
            controller_->on_external_disconnect();
        }
        return;
    }

    // During unpublishing, there maybe callback that switch to other coroutines.
    unpublishing_ = true;

    if ((err = controller_->on_unpublish(external_publish)) != srs_success) {
        srs_warn("hls: ignore unpublish failed %s", srs_error_desc(err).c_str());
        srs_freep(err);
    }

    enabled_ = false;
    unpublishing_ = false;

    // This teardown was internal, but a true external disconnect was captured while it yielded and
    // could not release the epoch itself. The worker is stopped and joined now, so release the
    // epoch exactly once here. An external teardown already released it through on_unpublish(true).
    if (external_disconnect_pending_ && controller_) {
        external_disconnect_pending_ = false;
        if (!external_publish) {
            controller_->on_external_disconnect();
        }
    }
}

srs_error_t SrsHls::on_audio(SrsMediaPacket *shared_audio, SrsFormat *format)
{
    srs_error_t err = srs_success;

    // An accepted new publisher starts its own epoch once the old teardown and disposal returned,
    // either here or from the periodic cycle. Media that arrives earlier is dropped and only its
    // cached sequence headers are replayed later, because the old epoch still owns the controller.
    if (pending_publish_ && (err = start_pending_publish()) != srs_success) {
        return srs_error_wrap(err, "hls: start pending publish");
    }

    if (suspended_ && (err = resume()) != srs_success) {
        return srs_error_wrap(err, "hls: resume");
    }

    // If not able to transmux to HLS, ignore.
    if (!enabled_ || unpublishing_)
        return err;
    if (async_reload_)
        return reload();

    // Ignore if no format->acodec, it means the codec is not parsed, or unknown codec.
    // @issue https://github.com/ossrs/srs/issues/1506#issuecomment-562079474
    // TODO: format->acodec is always not-nil, remove this check.
    if (!format->acodec_) {
        return err;
    }

    // update the hls time, for hls_dispose.
    last_update_time_ = srs_time_now_cached();

    SrsUniquePtr<SrsMediaPacket> audio(shared_audio->copy());

    // ts support audio codec: aac/mp3
    SrsAudioCodecId acodec = format->acodec_->id_;
    if (acodec != SrsAudioCodecIdAAC && acodec != SrsAudioCodecIdMP3) {
        return err;
    }

    // ignore sequence header
    srs_assert(format->audio_);
    // TODO: verify mp3 play by HLS.
    if (format->is_aac_sequence_header() || format->is_mp3_sequence_header()) {
        return controller_->on_sequence_header(audio.get(), format);
    }

    // TODO: FIXME: config the jitter of HLS.
    if ((err = jitter_->correct(audio.get(), SrsRtmpJitterAlgorithmOFF)) != srs_success) {
        return srs_error_wrap(err, "hls: jitter");
    }

    if ((err = controller_->write_audio(audio.get(), format)) != srs_success) {
        return srs_error_wrap(err, "hls: write audio");
    }

    return err;
}

srs_error_t SrsHls::on_video(SrsMediaPacket *shared_video, SrsFormat *format)
{
    srs_error_t err = srs_success;

    // An accepted new publisher starts its own epoch once the old teardown and disposal returned,
    // either here or from the periodic cycle. Media that arrives earlier is dropped and only its
    // cached sequence headers are replayed later, because the old epoch still owns the controller.
    if (pending_publish_ && (err = start_pending_publish()) != srs_success) {
        return srs_error_wrap(err, "hls: start pending publish");
    }

    if (suspended_ && (err = resume()) != srs_success) {
        return srs_error_wrap(err, "hls: resume");
    }

    // If not able to transmux to HLS, ignore.
    if (!enabled_ || unpublishing_)
        return err;
    if (async_reload_)
        return reload();

    // Ignore if no format->vcodec, it means the codec is not parsed, or unknown codec.
    // @issue https://github.com/ossrs/srs/issues/1506#issuecomment-562079474
    if (!format->vcodec_) {
        return err;
    }

    // update the hls time, for hls_dispose.
    last_update_time_ = srs_time_now_cached();

    SrsUniquePtr<SrsMediaPacket> video(shared_video->copy());

    // ignore info frame,
    // @see https://github.com/ossrs/srs/issues/288#issuecomment-69863909
    srs_assert(format->video_);
    if (format->video_->frame_type_ == SrsVideoAvcFrameTypeVideoInfoFrame) {
        return err;
    }

    srs_assert(format->vcodec_);
    if (format->vcodec_->id_ != SrsVideoCodecIdAVC && format->vcodec_->id_ != SrsVideoCodecIdHEVC) {
        return err;
    }

    // ignore sequence header avc and hevc
    // is avc|hevc|av1 sequence header check, but av1 packet already ignored above. so it's ok to use
    // below method.
    if (format->is_avc_sequence_header()) {
        return controller_->on_sequence_header(video.get(), format);
    }

    // TODO: FIXME: config the jitter of HLS.
    if ((err = jitter_->correct(video.get(), SrsRtmpJitterAlgorithmOFF)) != srs_success) {
        return srs_error_wrap(err, "hls: jitter");
    }

    if ((err = controller_->write_video(video.get(), format)) != srs_success) {
        return srs_error_wrap(err, "hls: write video");
    }

    // pithy print message.
    hls_show_mux_log();

    return err;
}

// LCOV_EXCL_START
void SrsHls::hls_show_mux_log()
{
    pprint_->elapse();

    if (!pprint_->can_print()) {
        return;
    }

    // the run time is not equals to stream time,
    // @see: https://github.com/ossrs/srs/issues/81#issuecomment-48100994
    // it's ok.
    srs_trace("-> " SRS_CONSTS_LOG_HLS " time=%" PRId64 "ms, sno=%d, ts=%s, dur=%dms, dva=%dp",
              pprint_->age(), controller_->sequence_no(), controller_->ts_url().c_str(),
              srsu2msi(controller_->duration()), controller_->deviation());
}
// LCOV_EXCL_STOP

