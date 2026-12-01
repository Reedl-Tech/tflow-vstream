#include "tflow-build-cfg.hpp"
#include <cstdlib>
#include <functional>
#include <thread>
#include <cassert>
#include <cmath>
#include <unistd.h>

#include <sys/eventfd.h>

#include <poll.h>

#include <linux/videodev2.h> //V4L2 stuff

#include <sys/ioctl.h>
#include <sys/mman.h>
#include <json11.hpp>

#include "tflow-buf.hpp"
#include "tflow-perfmon.hpp"

#include "tflow-v4l2enc.hpp"

void* TFlowEnc::_EncThread(void* ctx)
{
    TFlowEnc* m = (TFlowEnc*)ctx;

    m->EncThread();

    // TODO: Notify Parent thread ?

    return nullptr;
}

void TFlowEnc::updateStatistics(uint32_t _encoded_bytes)
{
    frames_encoded++;
    encoded_bytes += _encoded_bytes;

    PRESC(0xFF) {
        float actual_k_bitrate = NAN;
        clock_gettime(CLOCK_MONOTONIC, &wall_time_tp);
        double dt_sec = TFlowPerfMon::diff_timespec_msec(&wall_time_tp, &wall_time_prev_tp) / 1000;
        if (dt_sec > 0) {
            actual_k_bitrate = (encoded_bytes - encoded_bytes_prev) / dt_sec * 8 / 1000;
            encoded_bytes_prev = encoded_bytes;
            wall_time_prev_tp = wall_time_tp;
        }
        g_info("V4l2Driver: Frames encoded %d. Bitrate %5.1f kbit/sec", frames_encoded, actual_k_bitrate);
    }
}

void TFlowEnc::EncThread()
{
    int rc;
    int pending_drain = 0;
    struct timespec ts;

    g_info("Starting TFlow Video thread...");

    struct v4l2_buffer buffer;
    struct v4l2_plane plane[8];
    struct v4l2_event event;
    struct pollfd pollFds[2];

    // Note: After a buffer dequeued the same buffer 
    // can be reused w/o reinitialization.
    dqbuf_out.index = 0;
    dqbuf_out.type = output_buf_type;
    dqbuf_out.m.planes = dqbuf_out_plane;
    dqbuf_out.length = 1;
    dqbuf_out.memory = V4L2_MEMORY_MMAP;

    dqbuf_in.index = 0;
    dqbuf_in.type = input_buf_type;
    dqbuf_in.m.planes = dqbuf_in_plane;
    dqbuf_in.length = 1;
    dqbuf_in.memory = V4L2_MEMORY_MMAP;

    enc_thread_exit = 0;

    pollFds[0].events = POLLIN | POLLRDNORM | POLLOUT | POLLWRNORM | POLLRDBAND | POLLPRI | POLLERR;
    pollFds[0].fd = enc_dev_fd;

    pollFds[1].events = POLLIN;
    pollFds[1].fd = drain_event;

    while (!enc_thread_exit) {
        int rc = poll(pollFds, ARRAYSIZE(pollFds), 1000);

        if ((pollFds[0].revents & POLLOUT) || (pollFds[0].revents & POLLWRNORM)) {
            static int nok_cnt = 0;
            if (!((pollFds[0].revents & POLLIN) || (pollFds[0].revents & POLLRDNORM))) {
                // Workaround for unknown behavior. See comment below on
                // output buffer EAGAIN error.
                g_critical("V4l2Driver: ! NOK ! %d", nok_cnt++);
                usleep(1*100);
                continue;
            }
        }

        if (rc == 0) {
            if (pending_drain) enc_thread_exit = 1;

            g_critical("V4l2Driver: poll timedout");
            continue;
        } else if (rc < 0 && errno != EINTR && errno != EAGAIN) {
            g_critical("V4l2Driver: poll error %d", rc);
            assert(0);
            // onV4l2Error(EAGAIN);
            break;
        }
        if (pollFds[0].revents & POLLERR) {
            int err = errno;
            g_critical("V4l2Driver: poll error received (%d) - %s", errno, strerror(errno));

            if (err == 0) {
                // Happens when vpuenc started in parallel from gstreamer (by rtsp server)
                // Can't recover 
            }
            if (err == EAGAIN) {
            }
            break;
            // mError = true;
            // onV4l2Error(POLLERR);
        }

        if (pollFds[0].revents & POLLPRI) {
            g_debug("V4l2Driver: PRI received.\n");
            assert(0);
            memset(&event, 0, sizeof(event));
            if (!ioctl(enc_dev_fd, VIDIOC_DQEVENT, &event)) {
                g_debug("V4l2Driver: Received v4l2 event, type %#x", event.type);
                // onV4l2EventDone(&event);
            }
            else {
                g_critical("V4l2Driver: Error - can't dequeue an event (%d) - %s", errno, strerror(errno));
                assert(0);
            }
        }

        if ((pollFds[0].revents & POLLIN) || (pollFds[0].revents & POLLRDNORM)) {
            dqbuf_in.index = 0;
            dqbuf_in.flags = 0;

            if (!ioctl(enc_dev_fd, VIDIOC_DQBUF, &dqbuf_in)) {
                assert(dqbuf_in.index < input_bufs.size());
                // The buffer will be found by the timestamp upon encoding 
                // completed. Then input AUX data will be copied to output 
                // buffer and input buffer marked as free.
#if FRAME_DELAY_PROFILE
                TFlowBuf& buf = input_bufs[dqbuf_in.index];

                PRESC(0x1F) {
                    struct timespec buf_ts;
                    struct timespec now_ts;
                    buf_ts.tv_sec  = buf.ts.tv_sec;
                    buf_ts.tv_nsec = buf.ts.tv_usec * 1000;

                    clock_gettime(CLOCK_MONOTONIC, &now_ts);
                    double dt = TFlowPerfMon::diff_timespec_msec(&now_ts, &buf_ts);
                    g_critical("== 3 == Frame TS Encoded           [%d] %f (%d, %d)", 
                        dqbuf_in.sequence, dt, buf_ts.tv_nsec, now_ts.tv_nsec);
                }
#endif
            }
            else {
                int err = errno;
                if (err == EAGAIN) {
                    g_info("V4l2Driver: Drain completed");
                    break;
                }
                else {
                    g_critical("V4l2Driver: Error - failed to poll output buffer (%d) - %s",
                        errno, strerror(errno));
                }
            }
        }

        if ((pollFds[0].revents & POLLOUT) || (pollFds[0].revents & POLLWRNORM)) {
            dqbuf_out.index = 0;
            dqbuf_out.m.planes->bytesused = 0;
            dqbuf_out.flags = 0;

            if (!ioctl(enc_dev_fd, VIDIOC_DQBUF, &dqbuf_out)) {
                assert(dqbuf_out.index < output_bufs.size());
                TFlowBuf &buf = output_bufs[dqbuf_out.index];
                buf.v4l2_buf.m.planes->bytesused = dqbuf_out.m.planes->bytesused;
                buf.v4l2_buf.flags = dqbuf_out.flags;
                //buf.v4l2_buf.timestamp = dqbuf_out.timestamp;
                //buf.v4l2_buf.sequence = dqbuf_out.sequence;
                buf.state = TFlowBuf::BUF_STATE_APP;
                buf.ts = dqbuf_out.timestamp;
                // buf.sequence = dqbuf_out.sequence;  // V4L2 sequence doesn't correspond to our sequence 
                                                       //  and not propogated via an enqueued buffer.
                if (buf.v4l2_buf.m.planes->bytesused) {
                    updateStatistics(buf.v4l2_buf.m.planes->bytesused);
#if FRAME_DELAY_PROFILE
                    PRESC(0x1F) {
                        struct timespec buf_ts;
                        struct timespec now_ts;
                        buf_ts.tv_sec = buf.ts.tv_sec;
                        buf_ts.tv_nsec = buf.ts.tv_usec * 1000;

                        clock_gettime(CLOCK_MONOTONIC, &now_ts);
                        double dt = TFlowPerfMon::diff_timespec_msec(&now_ts, &buf_ts);
                        g_critical("== 4 == Frame TS Encoded ready     [%d] %f (%d, %d)", dqbuf_out.sequence, dt, buf_ts.tv_nsec, now_ts.tv_nsec);
                    }
#endif

                    onOutputReady(buf);
#if CODE_BROWSE
                    TFlowRTPVStreamer::onFrameEncoded(buf);
                        TFlowEnc::enqueueOutputBuffer(TFlowBuf &buf)
#endif
                }
                else {
                    g_critical("AV: === catch me");
                    assert(0);
                }
                if (dqbuf_out.flags & V4L2_BUF_FLAG_LAST) {
                    g_info("V4l2Driver: Last frame processed");
                    break;
                }
            }
            else {
                int err = errno;
                if (err == EAGAIN) {
                    // Do nothing. Happens than output ready before input
                    // In case of output dequeue while input not ready yet,
                    // EAGAIN will be returned and input won't be signaled 
                    // anymore. Need to be investigated more deeply.
                    // As a workaround - execute VIDIOC_DQBUF only then both
                    // input and output are signaled.
                    g_critical("V4l2Driver: Catch me");
                }
                else{
                    g_critical("V4l2Driver: Error - failed to poll input buffer (%d) - %s",
                        errno, strerror(errno));
                }
            }
        }

        if (pollFds[1].revents & POLLIN) {
            eventfd_t dummy_evt;
            eventfd_read(drain_event, &dummy_evt);

            // Initiate drain
            pending_drain = 1;  // In case of frame stream was never started 
                                // and there is nothing to drain, the drain_completed 
                                // never happens and the loop can't be terminated.

            struct v4l2_encoder_cmd drain_cmd = { 0 };
            drain_cmd.cmd = V4L2_ENC_CMD_STOP;
            int rc = ioctl(enc_dev_fd, VIDIOC_ENCODER_CMD, &drain_cmd);
            g_info("V4l2Driver: Encoder stop (%d)", rc);

            // Now let's process buffers normally until V4L2_BUF_FLAG_LAST 
            // flag is set. Actually it is not received. Probably it is IMX 
            // specific.
        }

    }

    // Deque all remaining input buffers if any
    for (auto& in_buf : input_bufs) {
        if (in_buf.state == TFlowBuf::BUF_STATE_DRIVER) {
            dqbuf_in.index = in_buf.index;
            dqbuf_in.flags = 0;
            ioctl(enc_dev_fd, VIDIOC_DQBUF, &dqbuf_in);
        }
    }

    g_info("V4l2Driver: Exiting encoder thread...");
    
    return;
}

void TFlowEnc::fillBuffer(TFlowBuf& buf_enc, const TFlowBuf& buf_in)
{
    const uint8_t* data_buff;
    size_t data_buff_len;

    data_buff = (uint8_t*)buf_in.start;
    data_buff_len = buf_in.length;

    // AV: Should be ommitted in case of AUX data  become much bigger.
    //     For ex. passing as an argument, as buf_in also holds copy of AUX data
    //     This excessive copy can be ommited.
    memcpy(buf_enc.aux_data, buf_in.aux_data, buf_in.aux_data_len);
    buf_enc.aux_data_len = buf_in.aux_data_len;

    buf_enc.ts = buf_in.ts;
    buf_enc.sequence = buf_in.sequence;

    if (in_frame_info.format == V4L2_PIX_FMT_NV12) {
        // Streamer uses NV12 as an input format
        g_critical("Enc: bad frame fmt 0x%04X", in_frame_info.format);
        assert(0);
        // ^^^ NV12 needs to be checked
        // memcpy(buf_enc.start, data_buff, data_buff_len);
    }
    else if (in_frame_info.format == V4L2_PIX_FMT_ABGR32) {
        memcpy(buf_enc.start, data_buff, data_buff_len);
        // TODO: consider zero copy buffer handling.
        //       I.e. pass src memory to encoder on creation.
    }
    else if (in_frame_info.format == V4L2_PIX_FMT_GREY) {
        // Convert GREY to NV12. 
        // Y += 16, U = 128, V = 128;
        // Let's ignore proper conversion (Y+=16) for a while, just copy Y 
        // component. UV component are not affected by GREY frame thus they can
        // be prefilled upon buffer creation. See TFlowWsVStreamer::restart()
        memcpy(buf_enc.start, data_buff, data_buff_len);
    }
    
}

int TFlowEnc::onFrame(const TFlowBuf& buf_in)
{
    TFlowBuf* buf_enc = getFreeInputBuffer();

    if (buf_enc) {
        // TODO: implemtent Meta data sending along with encoded frame
        //       to move dashboard rendering on the host side

        // Streamer receives aux data via shared memory
        // tflow_buf_in.aux_data = msg_consume->aux_data; 
        // tflow_buf_in.aux_data_len = msg_consume->aux_data_len; 

        fillBuffer(*buf_enc, buf_in);
        enqueueInputBuffer(*buf_enc);
    }
    else {
        static int cnt = 0;
        PRESC(0x3F) {
            g_info("Enc [%s ]: can't get free buffer %d. ", cfg->head.name, cnt++);
        }
    }

    return 0;
}

int TFlowEnc::onInputReleased(TFlowBuf& buf)
{
    assert(buf.state == TFlowBuf::BUF_STATE_DRIVER);
    
    buf.v4l2_buf.m.planes->bytesused = 0;
    buf.state = TFlowBuf::BUF_STATE_FREE;

    return 0;
}

int TFlowEnc::onOutputReady(TFlowBuf& buf)
{
    assert(buf.state == TFlowBuf::BUF_STATE_APP);
    int buf_matched = 0;

    buf.aux_data_len = 0;
    memset(buf.aux_data, 0xCC, sizeof(buf.aux_data));

    for (auto& b : input_bufs) {
        // For all INPUT buffers currently owned by the encodr driver find the 
        // one which corresponds to the OUTPUT buffer. In theory their index must 
        // match, but needs to be double checked as encoder sometime generate an
        // weird events (see EncThread() "NOK" and "Catch me" log message
        if (b.state != TFlowBuf::BUF_STATE_DRIVER) continue;

        if (buf.ts.tv_usec != b.ts.tv_usec || 
            buf.ts.tv_sec != b.ts.tv_sec) continue;

        if (b.index != buf.index) {
            g_info("enc in/out index mismatch");
        }

        memcpy(buf.aux_data, b.aux_data, b.aux_data_len);
        buf.aux_data_len = b.aux_data_len;
        buf.sequence = b.sequence;

        b.state = TFlowBuf::BUF_STATE_FREE;
        buf_matched = 1;
        break;
    }
    assert(buf_matched);

    // Application callback here
    if (app_onFrameEncoded) {
        app_onFrameEncoded(buf);
#if CODE_BROWSE
    TFlowWSVStreamer::onFrameEncoded(buf);
    TFlowRTPVStreamer::onFrameEncoded(buf);
    TFlowRTSPVStreamer::onFrameEncoded(buf);
#endif
    }
    else {
        enqueueOutputBuffer(buf);
    }

    return 0;
}

int TFlowEnc::isDriverOutputBuffers()
{
    if (!initialized) return false;

    for (auto& b : output_bufs) {
        if (b.state == TFlowBuf::BUF_STATE_DRIVER) {
            return true;
        }
    }
    return false;
}

TFlowBuf* TFlowEnc::getFreeInputBuffer()
{
    if (!initialized) return nullptr;

    for (auto &b : input_bufs) {
        if (b.state == TFlowBuf::BUF_STATE_FREE) {
            b.state = TFlowBuf::BUF_STATE_APP;
            // g_info("===ENC=== get free  %d   0x%08X", b.index, b.v4l2_buf.flags);
            return &b;
        }
    }
    g_critical("AV:===== No input buffers === ");
    return nullptr;
}

int TFlowEnc::enqueueOutputBuffer(TFlowBuf &buf)
{
    buf.v4l2_buf.flags = 0;
    buf.v4l2_buf.m.planes[0].bytesused = 0;
    buf.v4l2_buf.m.planes[0].data_offset = 0;

    // Put the buffer to driver's queue
    if (-1 == ioctl(enc_dev_fd, VIDIOC_QBUF, &buf.v4l2_buf)) {
        g_critical("Can't VIDIOC_QBUF (%d) - %s", errno, strerror(errno));
        return -1;
    }
    buf.state = TFlowBuf::BUF_STATE_DRIVER;

    return 0;
}

int TFlowEnc::enqueueInputBuffer(TFlowBuf &buf)
{
    struct timespec tp;

    if (!initialized) return 0;

    assert(buf.state == TFlowBuf::BUF_STATE_APP);

    // In assumption an application always provides full frame
    buf.v4l2_buf.m.planes[0].bytesused = buf.v4l2_buf.m.planes[0].length;
    buf.v4l2_buf.m.planes[0].data_offset = 0;
    buf.v4l2_buf.flags = 0;

    // Copy TFlowBuf timestamp to input V4L2 buffer, upon encoding this timestamp
    // will be copied to the encoded V4L2 buffer and we will match input TFlowBuf
    // by this timestamp.
    buf.v4l2_buf.timestamp = buf.ts; 
    buf.v4l2_buf.flags |= V4L2_BUF_FLAG_TIMESTAMP_COPY;
//    buf.v4l2_buf.sequence = buf.sequence;     // Sequency number won't be copied to encoded buffer

    // Put the buffer to driver's queue
    if (-1 == ioctl(enc_dev_fd, VIDIOC_QBUF, &buf.v4l2_buf)) {
        g_critical("Can't VIDIOC_QBUF (%d) - %s", errno, strerror(errno));
        return -1;
    }
    buf.state = TFlowBuf::BUF_STATE_DRIVER;
#if FRAME_DELAY_PROFILE
    PRESC(0x1F) {
        struct timespec buf_ts;
        struct timespec now_ts;
        buf_ts.tv_sec   = buf.ts.tv_sec;
        buf_ts.tv_nsec  = buf.ts.tv_usec * 1000;

        clock_gettime(CLOCK_MONOTONIC, &now_ts);
        double dt = TFlowPerfMon::diff_timespec_msec(&now_ts, &buf_ts);
        g_critical("== 2 == Frame TS on Encode         [%d] %f (%d, %d)",
            buf.sequence, dt, buf_ts.tv_nsec, now_ts.tv_nsec);
    }
#endif
    return 0;
}

int TFlowEnc::startStreams()
{
    v4l2_buf_type stream_type;
    int err = 0;
    int rc = 0;

    stream_type = output_buf_type;
    rc = ioctl(enc_dev_fd, VIDIOC_STREAMON, &stream_type);
    if (rc) {
        err = errno;
        g_warning("Error on starting stream (type=%d) - %d, %d",
            stream_type, rc, err);  // EINVAL 22
        return -1;
    }

    stream_type = input_buf_type;
    rc = ioctl(enc_dev_fd, VIDIOC_STREAMON, &input_buf_type);
    if (rc) {
        err = errno;
        g_warning("Error on starting stream (type=%d) - %d, %d",
            stream_type, rc, err);  // EINVAL 22
        return -1;
    }

    return 0;
}

int TFlowEnc::prepareBuffers()
{
    int rc = 0;
    v4l2_requestbuffers req{};

    /* 
     * Request buffers 
     */

    CLEAR(req);
    req.count = bufs_num;
    req.type = output_buf_type;
    req.memory = V4L2_MEMORY_MMAP;
    rc = ioctl(enc_dev_fd, VIDIOC_REQBUFS, &req);
    if (rc) {
        g_warning("Can't request output (type=%d) byffers (%d, %d) - %s", 
            req.type, rc, errno, strerror(errno));
        return -1;
    }
    // In theory codec may allocate less buffers than requested.
    // So, adopt the code below if trapped.
    assert(req.count == bufs_num); 
    output_bufs.reserve(bufs_num);

    for (int i = 0; i < bufs_num; i++) {
        output_bufs.emplace_back(enc_dev_fd, output_buf_type, i, 1);
#if CODE_BROWSE
        TFlowBuf(enc_dev_fd, output_fmt_type, i, 1);
#endif
    }

    CLEAR(req);
    req.count = bufs_num;
    req.type = input_buf_type;
    req.memory = V4L2_MEMORY_MMAP;
    rc = ioctl(enc_dev_fd, VIDIOC_REQBUFS, &req);
    if (rc) {
        g_warning("Can't request input (type=%d) byffers (%d, %d) - %s", 
            req.type, rc, errno, strerror(errno));
        return -1;
    }
    assert(req.count == bufs_num); 

    input_bufs.reserve(bufs_num);
    for (int i = 0; i < bufs_num; i++) {
        auto &in_buf = input_bufs.emplace_back(enc_dev_fd, input_buf_type, i, 1);
#if CODE_BROWSE
        TFlowBuf(enc_dev_fd, input_buf_type, i, 1);
#endif
        if (in_frame_info.format == V4L2_PIX_FMT_GREY) {
            // GREY to NV12 conversion.
            // The input buffer will be reused and GREY frame doesn't affect UV
            // components. Thus, prefill UV here and don't touch during a new 
            // frame copying.
            memset(in_buf.start, 128, in_buf.length);
        }
    }

    return rc;
}

void TFlowEnc::createPollThread()
{
    pthread_attr_t attr;

    pthread_cond_init(&th_cond, nullptr);
    pthread_attr_init(&attr);

    pthread_create(&th, &attr, _EncThread, this);
    pthread_attr_destroy(&attr);
}

int TFlowEnc::enumFrameInervals()
{
    int rc = 0;
    v4l2_frmivalenum  frame_interval = { 0 };

    frame_interval.pixel_format = V4L2_PIX_FMT_HEVC;
    frame_interval.width = in_frame_info.width;
    frame_interval.height = in_frame_info.height;
    frame_interval.index = 0;

    while (rc == 0) {
        rc = ioctl(enc_dev_fd, VIDIOC_ENUM_FRAMEINTERVALS, &frame_interval);
        if (rc) {
            // IOCTL is optional, so don't be too severe on errors.
            if (errno != ENOTTY) {  
                g_warning("Error on VIDIOC_ENUM_FRAMEINTERVALS (%d) - %s",
                    errno, strerror(errno));
            }
            break;
        }
        if (frame_interval.type == V4L2_FRMIVAL_TYPE_DISCRETE) {
            g_debug("VIDIOC_ENUM_FRAMEINTERVALS: discrete %d/%d",
                frame_interval.discrete.numerator, frame_interval.discrete.denominator);
        }
        else if (frame_interval.type == V4L2_FRMIVAL_TYPE_STEPWISE) {
            g_debug("VIDIOC_ENUM_FRAMEINTERVALS: stepwise %d/%d + %d/%d ... %d/%d",
                frame_interval.stepwise.min.numerator,  frame_interval.stepwise.min.denominator,
                frame_interval.stepwise.step.numerator, frame_interval.stepwise.step.denominator,
                frame_interval.stepwise.max.numerator,  frame_interval.stepwise.max.denominator);
        }
        frame_interval.index++;
    }

    return 0;
}

int TFlowEnc::setFrameInterval()
{
    int rc;
    v4l2_streamparm param;
    CLEAR(param);
    param.type = input_buf_type;

    param.parm.output.timeperframe.numerator = 1;
    param.parm.output.timeperframe.denominator = 30;
    rc = ioctl(enc_dev_fd, VIDIOC_S_PARM, &param);
    if (-1 == rc) {
        g_critical("Can't VIDIOC_S_PARM (%d) - %s", errno, strerror(errno));
        return -1;
    }
    return 0;
}

int TFlowEnc::setInputFormat()
{
    uint32_t enc_frame_fmt;

    switch (in_frame_info.format) {
    case V4L2_PIX_FMT_GREY:
        enc_frame_fmt = V4L2_PIX_FMT_NV12;
        break;
    case V4L2_PIX_FMT_ABGR32:
        enc_frame_fmt = V4L2_PIX_FMT_ABGR32;
        break;
    default:
        g_critical("Unsupported video format 0x%08X", in_frame_info.format);
        assert(0);
    }

    v4l2_format v4l2_fmt = {0};

    v4l2_fmt.type = input_buf_type;
    if (-1 == ioctl(enc_dev_fd, VIDIOC_G_FMT, &v4l2_fmt)) {
        g_warning("Can't VIDIOC_G_FMT (%d) - %s", errno, strerror(errno));
        return -1;
    }

    // TODO: match format with one from encoder's ENUM
    // Set parameters passed as inputs to constructor
    v4l2_fmt.fmt.pix_mp.width = in_frame_info.width;
    v4l2_fmt.fmt.pix_mp.height = in_frame_info.height;
    v4l2_fmt.fmt.pix_mp.pixelformat = enc_frame_fmt;    // V4L2_PIX_FMT_BGR32; V4L2_PIX_FMT_NV12
//    v4l2_fmt.v4l2_fmt.pix_mp.field = V4L2_FIELD_NONE;

    if (-1 == ioctl(enc_dev_fd, VIDIOC_S_FMT, &v4l2_fmt)) {
        g_critical("Can't VIDIOC_S_FMT (%d) - %s", errno, strerror(errno));
        return -1;
    }

    // Encoder may request another plane WxH despite enumerated frame sizes.
    // As Encoder gets frame's configuration from a parent module (BufCli),
    // please modify one's configuration accordingly.
    // assert(width ==  v4l2_fmt.v4l2_fmt.pix_mp.plane_fmt[0].bytesperline); <-- not valid for ABGR format

    return 0;
}

int TFlowEnc::setOutputFormat()
{
    v4l2_format fmt = {0};

    fmt.type = output_buf_type;
    if (-1 == ioctl(enc_dev_fd, VIDIOC_G_FMT, &fmt)) {
        g_warning("Can't VIDIOC_G_FMT (%d) - %s ", errno, strerror(errno));
        return -1;
    }

    if (cfg->codec.v.num == TFlowEncUI::ENC_CODEC_H264) {
        fmt.fmt.pix_mp.pixelformat = V4L2_PIX_FMT_H264;
    }
    else if (cfg->codec.v.num == TFlowEncUI::ENC_CODEC_H265) {
        fmt.fmt.pix_mp.pixelformat = V4L2_PIX_FMT_HEVC;
    }
    else {
        g_critical("V4l2Driver: Bad codec type - %d", cfg->codec.v.num);
        assert(0);
    }

    if (-1 == ioctl(enc_dev_fd, VIDIOC_S_FMT, &fmt)) {
        g_warning("Can't VIDIOC_S_FMT (%d) - %s", errno, strerror(errno));
        return -1;
    }
    return 0;
}

int TFlowEnc::subscribeEvent(unsigned int event_type) {
    int rc = 0;
    struct v4l2_event_subscription event;
    memset(&event, 0, sizeof(event));
    event.type = event_type;
    g_info("subscribeEvent: type %d", event_type);
    rc = ioctl(enc_dev_fd, VIDIOC_SUBSCRIBE_EVENT, &event);
    if (rc) {
        g_critical("subscribeEvent: error (%d, %d) - %s", 
            rc, errno, strerror(errno));
        return rc;
    }
    return 0;
}

int TFlowEnc::unsubscribeEvent(unsigned int event_type)
{
    int rc = 0;
    struct v4l2_event_subscription event;
    memset(&event, 0, sizeof(event));
    event.type = event_type;
    g_info("unsubscribeEvent: type %d", event_type);
    rc = ioctl(enc_dev_fd, VIDIOC_UNSUBSCRIBE_EVENT, &event);
    if (rc) {
        g_critical("unsubscribeEvent: error (%d, %d) - %s", 
            rc, errno, strerror(errno));
        return rc;
    }
    return 0;
}

int TFlowEnc::enumFmt(enum v4l2_buf_type fmt_type)
{
    /*
        VIDIOC_ENUM_FMT: Y/UV 4:2:0               (NV12, 0x3231564E) STEPWISE 136+2..1920 x 136+2..8192 Flags: 0x00000000
        VIDIOC_ENUM_FMT: Y/UV 4:2:0 (N-C)         (NM12, 0x32314D4E) STEPWISE 136+2..1920 x 136+2..8192 Flags: 0x00000000
        VIDIOC_ENUM_FMT: Planar YUV 4:2:0 (N-C)   (YM12, 0x32314D59) STEPWISE 136+2..1920 x 136+2..8192 Flags: 0x00000000
        VIDIOC_ENUM_FMT: Planar YUV 4:2:0         (YU12, 0x32315559) STEPWISE 136+2..1920 x 136+2..8192 Flags: 0x00000000
        VIDIOC_ENUM_FMT: Y/VU 4:2:0 (N-C)         (NM21, 0x31324D4E) STEPWISE 136+2..1920 x 136+2..8192 Flags: 0x00000000
        VIDIOC_ENUM_FMT: Y/VU 4:2:0               (NV21, 0x3132564E) STEPWISE 136+2..1920 x 136+2..8192 Flags: 0x00000000
        VIDIOC_ENUM_FMT: YUYV 4:2:2               (YUYV, 0x56595559) STEPWISE 136+2..1920 x 136+2..8192 Flags: 0x00000000
        VIDIOC_ENUM_FMT: 16-bit RGB 5-6-5         (RGBP, 0x50424752) STEPWISE 136+2..1920 x 136+2..8192 Flags: 0x00000000
        VIDIOC_ENUM_FMT: BGR16                    (BGRP, 0x50524742) STEPWISE 136+2..1920 x 136+2..8192 Flags: 0x00000000
        VIDIOC_ENUM_FMT: 16-bit A/XRGB 1-5-5-5    (RGBO, 0x4F424752) STEPWISE 136+2..1920 x 136+2..8192 Flags: 0x00000000
        VIDIOC_ENUM_FMT: 32-bit RGBA 8-8-8-8      (AB24, 0x34324241) STEPWISE 136+2..1920 x 136+2..8192 Flags: 0x00000000
        VIDIOC_ENUM_FMT: 32-bit BGRA/X 8-8-8-8    (BGR4, 0x34524742) STEPWISE 136+2..1920 x 136+2..8192 Flags: 0x00000000
        VIDIOC_ENUM_FMT: 32-bit BGRA 8-8-8-8      (AR24, 0x34325241) STEPWISE 136+2..1920 x 136+2..8192 Flags: 0x00000000
        VIDIOC_ENUM_FMT: 32-bit RGBX 8-8-8-8      (XB24, 0x34324258) STEPWISE 136+2..1920 x 136+2..8192 Flags: 0x00000000
    */

    v4l2_fmtdesc fmtdesc = { 0 };

    enum v4l2_buf_type a;
    fmtdesc.index = 0;
    fmtdesc.type = fmt_type;

    while (-1 != ioctl(enc_dev_fd, VIDIOC_ENUM_FMT, &fmtdesc)) {
        v4l2_frmsizeenum frmsize = { 0 };

        frmsize.pixel_format = fmtdesc.pixelformat;
        frmsize.index = 0;
        while (-1 != ioctl(enc_dev_fd, VIDIOC_ENUM_FRAMESIZES, &frmsize)) {
            //struct fmt_info fmt_info_cam = {
            //    .fmt_cc = {.u32 = fmtdesc.pixelformat},
            //    .frmsize = frmsize,
            //};

            uint32_t fourcc = fmtdesc.pixelformat;
            std::string fourcc_str = "";
            fourcc_str += (char)((fourcc       ) & 0xff);
            fourcc_str += (char)((fourcc >>  8 ) & 0xff);
            fourcc_str += (char)((fourcc >> 16 ) & 0xff);
            fourcc_str += (char)((fourcc >> 24 ) & 0xff);

            char frm_size[64] = {0};
            switch ( frmsize.type ) {
            case V4L2_FRMSIZE_TYPE_DISCRETE:
                snprintf(frm_size, sizeof(frm_size)-1, "DISCRETE %d x %d", frmsize.discrete.width, frmsize.discrete.height);
                //fmt_info_cam.height = frmsize.discrete.height;
                //fmt_info_cam.width = frmsize.discrete.width;
                break;
            case V4L2_FRMSIZE_TYPE_STEPWISE:
                snprintf(frm_size, sizeof(frm_size)-1, "STEPWISE %d+%d..%d x %d+%d..%d", 
                    frmsize.stepwise.min_width, frmsize.stepwise.step_width, frmsize.stepwise.max_width,
                    frmsize.stepwise.min_height, frmsize.stepwise.step_height, frmsize.stepwise.max_height);
                    // Needs to be updated from the user config on format selection 
                    //fmt_info_cam.height = 0;
                    //fmt_info_cam.width = 0;
                break;
            case V4L2_FRMSIZE_TYPE_CONTINUOUS:
                snprintf(frm_size, sizeof(frm_size)-1, "CONTINUOUS");
                break;
            }

            g_debug("VIDIOC_ENUM_FMT: %-24s (%s, 0x%08X) %s Flags: 0x%08X",
                fmtdesc.description,  
                fourcc_str.c_str(), fmtdesc.pixelformat,
                frm_size,
                fmtdesc.flags);

            frmsize.index++;
        }
        fmtdesc.index++;
    }

    return 0;
}

int TFlowEnc::Init()
{
    int rc = 0;
    rc = queryCapability();
    if (rc) return rc;

    enumFmt(output_buf_type);

    rc = setOutputFormat();
    if (rc) return rc;

    enumFmt(input_buf_type);

    rc = setInputFormat();
    if (rc) return rc;

    enumFrameInervals();
    rc = setFrameInterval();
    if (rc) return rc;

    rc = onConfig(true);
    //if (rc) return rc;

    prepareBuffers();

    rc = startStreams();
    if (rc) return rc;

    for (auto& b : output_bufs) {
        enqueueOutputBuffer(b);
    }

    usleep(100 * 1000); // TODO: Why?

    createPollThread();

    return 0;
}

int TFlowEnc::Open()
{
    std::string enc_card_name("vsi_v4l2enc");
    for (int dev_num = 0; dev_num < 5; dev_num++) {
        char dev_name[16] = {};
        snprintf(dev_name, sizeof(dev_name), "/dev/video%d", dev_num);

        int dev_fd = open(dev_name, O_RDWR | O_NONBLOCK, 0);    // 

        if (dev_fd == -1) continue;

        memset(&capa, 0, sizeof(capa));
        if (0 == ioctl(dev_fd, VIDIOC_QUERYCAP, &capa)) {
            // Looking for encoder
            // vsi_v4l2enc (platform:vsi_v4l2enc): /dev/video0

            if (0 == strncmp((char*)capa.card, enc_card_name.c_str(), enc_card_name.length())) {
                // Found an HW ENCODER!
                g_info("Dev %s: Card %s, Driver %s - selected", dev_name, capa.card, capa.driver);
                enc_dev_fd = dev_fd;
                return 0;
            }
            g_debug("Dev %s: Card %s, Driver %s - skipped", dev_name, capa.card, capa.driver);
        }
    }
    return -1;
}

const char* TFlowEnc::v4l2buf_flags2str(uint32_t flags)
{
    static std::string flags_str;
    flags_str = "";
//    flags_str += (flags &  0x00000001) ? " MAPPED"              : "";    
//    flags_str += (flags &  0x00000002) ? " QUEUED"              : "";     // V4L2_BUF_FLAG_QUEUED
//    flags_str += (flags &  0x00000004) ? " DONE"                : "";     // V4L2_BUF_FLAG_DONE
    flags_str += (flags &  0x00000040) ? " ERROR"               : "";       // V4L2_BUF_FLAG_ERROR
    flags_str += (flags &  0x00000008) ? " KEYFRAME"            : "";       // V4L2_BUF_FLAG_KEYFRAME
    flags_str += (flags &  0x00000010) ? " PFRAME"              : "";       // V4L2_BUF_FLAG_PFRAME
    flags_str += (flags &  0x00000020) ? " BFRAME"              : "";       // V4L2_BUF_FLAG_BFRAME
    flags_str += (flags &  0x00000100) ? " TIMECODE"            : "";       // V4L2_BUF_FLAG_TIMECODE
    flags_str += (flags &  0x00000400) ? " PREPARED"            : "";       // V4L2_BUF_FLAG_PREPARED
    flags_str += (flags &  0x00000800) ? " NO_CACHE_INVALIDATE" : "";       // V4L2_BUF_FLAG_NO_CACHE_INVALIDATE
    flags_str += (flags &  0x00001000) ? " NO_CACHE_CLEAN"      : "";       // V4L2_BUF_FLAG_NO_CACHE_CLEAN
    flags_str += (flags &  0x00100000) ? " LAST"                : "";       // V4L2_BUF_FLAG_LAST
    flags_str += (flags &  0x00002000) ? " TIMESTAMP_MONOTONIC" : "";       // V4L2_BUF_FLAG_TIMESTAMP_MONOTONIC
//    flags_str += (flags &  0x00004000) ? " TIMESTAMP_COPY"      : "";     // V4L2_BUF_FLAG_TIMESTAMP_COPY
    flags_str += (flags &  0x00070000) ? " TSTAMP_SRC_MASK"     : "";       // V4L2_BUF_FLAG_TSTAMP_SRC_MASK
    flags_str += (flags &  0x00000000) ? " TSTAMP_SRC_EOF"      : "";       // V4L2_BUF_FLAG_TSTAMP_SRC_EOF
    flags_str += (flags &  0x00010000) ? " TSTAMP_SRC_SOE"      : "";       // V4L2_BUF_FLAG_TSTAMP_SRC_SOE

    return flags_str.c_str();
}

int TFlowEnc::queryCapability()
{
   /*
        Driver name  : vsi_v4l2
        Card         : vsi_v4l2enc
        Bus info     : platform:vsi_v4l2enc
        Version      : 394804
        Capabilities : 0x84204000
                VIDEO_M2M_MPLANE        0x00004000
                EXT_PIX_FORMAT          0x00200000
                STREAMING               0x04000000
                DEVICE_CAPS             0x80000000
        Device capab.: 0x04204000
    */

    CLEAR(capa);

    if (-1 == ioctl(enc_dev_fd, VIDIOC_QUERYCAP, &capa)) {
        g_critical("Can't VIDIOC_QUERYCAP (%d - %s)", errno, strerror(errno));
        return -1;
    }

    std::string caps_str = "";
        caps_str += (capa.capabilities & V4L2_CAP_VIDEO_CAPTURE         ) ? "\t\tVIDEO_CAPTURE           0x00000001\r\n" : "";
        caps_str += (capa.capabilities & V4L2_CAP_VIDEO_OUTPUT          ) ? "\t\tVIDEO_OUTPUT            0x00000002\r\n" : "";
        caps_str += (capa.capabilities & V4L2_CAP_VIDEO_OVERLAY         ) ? "\t\tVIDEO_OVERLAY           0x00000004\r\n" : "";
        caps_str += (capa.capabilities & V4L2_CAP_VBI_CAPTURE           ) ? "\t\tVBI_CAPTURE             0x00000010\r\n" : "";
        caps_str += (capa.capabilities & V4L2_CAP_VBI_OUTPUT            ) ? "\t\tVBI_OUTPUT              0x00000020\r\n" : "";
        caps_str += (capa.capabilities & V4L2_CAP_SLICED_VBI_CAPTURE    ) ? "\t\tSLICED_VBI_CAPTURE      0x00000040\r\n" : "";
        caps_str += (capa.capabilities & V4L2_CAP_SLICED_VBI_OUTPUT     ) ? "\t\tSLICED_VBI_OUTPUT       0x00000080\r\n" : "";
        caps_str += (capa.capabilities & V4L2_CAP_RDS_CAPTURE           ) ? "\t\tRDS_CAPTURE             0x00000100\r\n" : "";
        caps_str += (capa.capabilities & V4L2_CAP_VIDEO_OUTPUT_OVERLAY  ) ? "\t\tVIDEO_OUTPUT_OVERLAY    0x00000200\r\n" : "";
        caps_str += (capa.capabilities & V4L2_CAP_HW_FREQ_SEEK          ) ? "\t\tHW_FREQ_SEEK            0x00000400\r\n" : "";
        caps_str += (capa.capabilities & V4L2_CAP_RDS_OUTPUT            ) ? "\t\tRDS_OUTPUT              0x00000800\r\n" : "";
        caps_str += (capa.capabilities & V4L2_CAP_VIDEO_CAPTURE_MPLANE  ) ? "\t\tVIDEO_CAPTURE_MPLANE    0x00001000\r\n" : "";
        caps_str += (capa.capabilities & V4L2_CAP_VIDEO_OUTPUT_MPLANE   ) ? "\t\tVIDEO_OUTPUT_MPLANE     0x00002000\r\n" : "";
        caps_str += (capa.capabilities & V4L2_CAP_VIDEO_M2M_MPLANE      ) ? "\t\tVIDEO_M2M_MPLANE        0x00004000\r\n" : "";
        caps_str += (capa.capabilities & V4L2_CAP_VIDEO_M2M             ) ? "\t\tVIDEO_M2M               0x00008000\r\n" : "";
        caps_str += (capa.capabilities & V4L2_CAP_TUNER                 ) ? "\t\tTUNER                   0x00010000\r\n" : "";
        caps_str += (capa.capabilities & V4L2_CAP_AUDIO                 ) ? "\t\tAUDIO                   0x00020000\r\n" : "";
        caps_str += (capa.capabilities & V4L2_CAP_RADIO                 ) ? "\t\tRADIO                   0x00040000\r\n" : "";
        caps_str += (capa.capabilities & V4L2_CAP_MODULATOR             ) ? "\t\tMODULATOR               0x00080000\r\n" : "";
        caps_str += (capa.capabilities & V4L2_CAP_SDR_CAPTURE           ) ? "\t\tSDR_CAPTURE             0x00100000\r\n" : "";
        caps_str += (capa.capabilities & V4L2_CAP_EXT_PIX_FORMAT        ) ? "\t\tEXT_PIX_FORMAT          0x00200000\r\n" : "";
        caps_str += (capa.capabilities & V4L2_CAP_SDR_OUTPUT            ) ? "\t\tSDR_OUTPUT              0x00400000\r\n" : "";
        caps_str += (capa.capabilities & V4L2_CAP_META_CAPTURE          ) ? "\t\tMETA_CAPTURE            0x00800000\r\n" : "";
        caps_str += (capa.capabilities & V4L2_CAP_READWRITE             ) ? "\t\tREADWRITE               0x01000000\r\n" : "";
        caps_str += (capa.capabilities & V4L2_CAP_ASYNCIO               ) ? "\t\tASYNCIO                 0x02000000\r\n" : "";
        caps_str += (capa.capabilities & V4L2_CAP_STREAMING             ) ? "\t\tSTREAMING               0x04000000\r\n" : "";
        caps_str += (capa.capabilities & V4L2_CAP_META_OUTPUT           ) ? "\t\tMETA_OUTPUT             0x08000000\r\n" : "";
        caps_str += (capa.capabilities & V4L2_CAP_TOUCH                 ) ? "\t\tTOUCH                   0x10000000\r\n" : "";
        caps_str += (capa.capabilities & V4L2_CAP_IO_MC                 ) ? "\t\tIO_MC                   0x20000000\r\n" : "";
        caps_str += (capa.capabilities & V4L2_CAP_DEVICE_CAPS           ) ? "\t\tDEVICE_CAPS             0x80000000\r\n" : "";

    g_info("VIDIOC_QUERYCAP:\r\n"
        "\tDriver name  : %s\r\n"
        "\tCard         : %s\r\n"
        "\tBus info     : %s\r\n"
        "\tVersion      : %d\r\n"
        "\tCapabilities : 0x%08X\r\n%s"
        "\tDevice capab.: 0x%08X",
        capa.driver, capa.card, capa.bus_info, capa.version, 
    	capa.capabilities, caps_str.c_str(), capa.device_caps);

    if (!(capa.capabilities & V4L2_CAP_STREAMING)) {
        g_critical("Ooops, streaming is not supported by device");
        return -1;
    }

    if ( capa.capabilities & V4L2_CAP_VIDEO_M2M_MPLANE ) {
        input_buf_type = V4L2_BUF_TYPE_VIDEO_OUTPUT_MPLANE;
        output_buf_type = V4L2_BUF_TYPE_VIDEO_CAPTURE_MPLANE;
    }
    else {
        input_buf_type = V4L2_BUF_TYPE_VIDEO_OUTPUT;
        output_buf_type = V4L2_BUF_TYPE_VIDEO_CAPTURE;
    }

    return 0;
}

TFlowEnc::~TFlowEnc()
{
    // Stop the thread
    eventfd_write(drain_event, 1);

    // Wait until all buffers released
    int rc = pthread_join(th, nullptr);

    close(enc_dev_fd);
    enc_dev_fd = -1;

    // Release buffers' memory
    input_bufs.clear();
    output_bufs.clear();

#if CODE_BROWSE
    TFlowBuf::~TFlowBuf()
#endif

}

TFlowEnc::TFlowEnc(const struct frame_info &_in_frame_info,
    const TFlowEncCfg::cfg_v4l2_enc *v4l2_enc_cfg,
    std::function<int(TFlowBuf &buf)> _app_onFrameEncoded) :
    app_onFrameEncoded(_app_onFrameEncoded)
{
    int rc = 0;
    initialized = 0;
    enc_dev_fd = -1;

    cfg = v4l2_enc_cfg;

    CLEAR(capa);

    frames_encoded = 0;
    encoded_bytes = 0;  
    encoded_bytes_prev = 0;  

    clock_gettime(CLOCK_MONOTONIC, &wall_time_tp);
    wall_time_prev_tp = wall_time_tp;

    struct timespec wall_time_tp;
    struct timespec wall_time_prev_tp;

    // Poll thread related
    CLEAR(th);
    CLEAR(th_cond);

    enc_thread_exit = 0;
    drain_event = eventfd(0, 0);

    // v4l2_fmt type set on Init()
    input_buf_type = (enum v4l2_buf_type)0;
    output_buf_type = (enum v4l2_buf_type)0;

    // TODO: Validate in_frame_info width x height for bad values
    //       or check on Encoder init() upon frame sizes enumeration
    in_frame_info = _in_frame_info;
    in_enc_fmt = 0; // Set in Init();

    // Template used on DQBUF 
    memset(&dqbuf_out, 0, sizeof(dqbuf_out));
    memset(&dqbuf_out_plane[0], 0, sizeof(dqbuf_out_plane));

    memset(&dqbuf_in, 0, sizeof(dqbuf_in));
    memset(&dqbuf_in_plane[0], 0, sizeof(dqbuf_in_plane));

    rc |= Open();
    rc |= Init();

    if (rc) {
        g_critical("Can't start encoder (%d) - %s", errno, strerror(errno));
    }
    else {
        initialized = 1;
    }
 }    

void TFlowEnc::onConfigValidate(json11::Json::object& j_out_params, TFlowEncCfg::cfg_v4l2_enc* rw_cfg)
{
    // Check limits and fix values if necessary
    // ...
    // Parameters are validate and fixed via rw_cfg pointer and then onConfig
    // uses internal R/O pointer to access these parameters

    // QP limit
    // GOP limit
    // Profile
    // ...

    // Stop Encoder here if required for reconfiguration or introduce a 
    // dedicated flag for Stop/Start

    g_info("TFlowEnc: OK");
    return;

}

int TFlowEnc::onConfig(int force_update)
{
    int rc;

    // force_update - normally used in constructor for initial parameters
    //                setup.

    // On non-runtime reconfiguration restart Encoder
    //

    // 

    if (cfg->codec.flags & TFlowCtrl::FIELD_FLAG::CHANGED) {
        // can't be changed on the fly - restart required
        return -1;
    }

    enum {
        HEVC_CTRL_HEVC_PROFILE,
        HEVC_CTRL_HEVC_MIN_QP,
        HEVC_CTRL_HEVC_MAX_QP,
        HEVC_CTRL_HEVC_I_FRAME_QP,
        HEVC_CTRL_HEVC_P_FRAME_QP,
        HEVC_CTRL_GOP_SIZE,
        HEVC_CTRL_BITRATE_MODE,
        HEVC_CTRL_BITRATE,
    };

    struct v4l2_ext_control hevc_ctrls[] = {
        ARRAY_INIT_IDX(HEVC_CTRL_HEVC_PROFILE   ) {.id = V4L2_CID_MPEG_VIDEO_HEVC_PROFILE,    .size = 0, .value64 = 0 },
        ARRAY_INIT_IDX(HEVC_CTRL_HEVC_MIN_QP    ) {.id = V4L2_CID_MPEG_VIDEO_HEVC_MIN_QP,     .size = 0, .value64 = 0 },
        ARRAY_INIT_IDX(HEVC_CTRL_HEVC_MAX_QP    ) {.id = V4L2_CID_MPEG_VIDEO_HEVC_MAX_QP,     .size = 0, .value64 = 0 },
        ARRAY_INIT_IDX(HEVC_CTRL_HEVC_I_FRAME_QP) {.id = V4L2_CID_MPEG_VIDEO_HEVC_I_FRAME_QP, .size = 0, .value64 = 0 },
        ARRAY_INIT_IDX(HEVC_CTRL_HEVC_P_FRAME_QP) {.id = V4L2_CID_MPEG_VIDEO_HEVC_P_FRAME_QP, .size = 0, .value64 = 0 },
        ARRAY_INIT_IDX(HEVC_CTRL_GOP_SIZE       ) {.id = V4L2_CID_MPEG_VIDEO_GOP_SIZE,        .size = 0, .value64 = 0 },
        ARRAY_INIT_IDX(HEVC_CTRL_BITRATE_MODE   ) {.id = V4L2_CID_MPEG_VIDEO_BITRATE_MODE,    .size = 0, .value64 = 0 },
        ARRAY_INIT_IDX(HEVC_CTRL_BITRATE        ) {.id = V4L2_CID_MPEG_VIDEO_BITRATE,         .size = 0, .value64 = 0 },
    };

    struct v4l2_ext_controls ext_controls = {
        .which = V4L2_CTRL_WHICH_CUR_VAL, .count = ARRAYSIZE(hevc_ctrls), .error_idx = 0,
        .request_fd = enc_dev_fd, .controls = hevc_ctrls};

    rc = ioctl(enc_dev_fd, VIDIOC_G_EXT_CTRLS, &ext_controls);
    if (rc) {
        // EACCES  || ENOSPC 
        g_warning("TFlowEnc: Error reading external controls");
        return 0;
    }

    if (cfg->profile.flags & TFlowCtrl::FIELD_FLAG::CHANGED || force_update) {
        hevc_ctrls[HEVC_CTRL_HEVC_PROFILE].value = cfg->profile.v.num;
    }

    if (cfg->qp.flags & TFlowCtrl::FIELD_FLAG::CHANGED || force_update) {
        hevc_ctrls[HEVC_CTRL_HEVC_MIN_QP].value = (*cfg->qp.v.vnum)[0];
        hevc_ctrls[HEVC_CTRL_HEVC_MAX_QP].value = (*cfg->qp.v.vnum)[1];
    }

    if (cfg->qp_i.flags & TFlowCtrl::FIELD_FLAG::CHANGED || force_update) {
        hevc_ctrls[HEVC_CTRL_HEVC_I_FRAME_QP].value = cfg->qp_i.v.num - 1;      /* Actual range is -1 .. 51, slider is 0..52 */
    }

    if (cfg->qp_p.flags & TFlowCtrl::FIELD_FLAG::CHANGED || force_update) {
        hevc_ctrls[HEVC_CTRL_HEVC_P_FRAME_QP].value = cfg->qp_p.v.num - 1;      /* Actual range is -1 .. 51, slider is 0..52 */
    }

    if (cfg->gop_size.flags & TFlowCtrl::FIELD_FLAG::CHANGED || force_update) {
        hevc_ctrls[HEVC_CTRL_GOP_SIZE].value = cfg->gop_size.v.num;
    }

    if (cfg->bitrate_mode.flags & TFlowCtrl::FIELD_FLAG::CHANGED || force_update) {
        hevc_ctrls[HEVC_CTRL_BITRATE_MODE].value = cfg->bitrate_mode.v.num;
    }

    if (cfg->bitrate.flags & TFlowCtrl::FIELD_FLAG::CHANGED || force_update) {
        hevc_ctrls[HEVC_CTRL_BITRATE].value = cfg->bitrate.v.num;
    }

    rc = ioctl(enc_dev_fd, VIDIOC_S_EXT_CTRLS, &ext_controls);
    if (rc) {
        // EACCES  || ENOSPC 
        g_warning("TFlowEnc: Error setting controls (%d) - %s", errno, strerror(errno));
        return 0;
    }
    else {

    }

    return 0;
}

// V4L2_CID_MPEG_VIDEO_FORCE_KEY_FRAME

