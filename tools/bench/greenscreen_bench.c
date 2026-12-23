#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <linux/videodev2.h>
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <time.h>
#include <unistd.h>

#if defined(__ARM_NEON) || defined(__ARM_NEON__)
#include <arm_neon.h>
#define HAVE_NEON 1
#else
#define HAVE_NEON 0
#endif

static double now_ms(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return ts.tv_sec * 1000.0 + ts.tv_nsec / 1e6;
}

static double read_temp_c(void) {
    FILE *f = fopen("/sys/class/thermal/thermal_zone0/temp", "r");
    if (!f) return -1.0;
    int mdeg = 0;
    if (fscanf(f, "%d", &mdeg) != 1) mdeg = -1000;
    fclose(f);
    return mdeg / 1000.0;
}

typedef struct {
    const uint8_t *fg_y, *fg_u, *fg_v;
    const uint8_t *bg_y, *bg_u, *bg_v;
    uint8_t *out_y, *out_u, *out_v;
    int width, height;
    int row_start, row_end; // in chroma rows (height / 2)
    uint8_t key_u, key_v;
    uint16_t tol_lo2, tol_hi2;
} key_job_t;

static inline uint8_t blend_u8(uint8_t fg, uint8_t bg, uint8_t a) {
    // a = 255 => fg, a = 0 => bg
    return (uint8_t)((fg * (uint16_t)a + bg * (uint16_t)(255 - a) + 128) >> 8);
}

static void chroma_key_slice(const key_job_t *j) {
    const int cw = j->width / 2;
    const int w = j->width;
    const int shift = 3; // scale factor for soft feathering: (dist2 - lo2) >> shift -> 0..255
    (void)shift;

#if HAVE_NEON
    const uint8x8_t v_key_u = vdup_n_u8(j->key_u);
    const uint8x8_t v_key_v = vdup_n_u8(j->key_v);
    const uint16x8_t v_lo2 = vdupq_n_u16(j->tol_lo2);
    const uint8x8_t v_255 = vdup_n_u8(255);
    const uint8x16_t v_255_q = vdupq_n_u8(255);
    // Feather range: ramp alpha from 0 at tol_lo2 to 255 at tol_lo2 + 255*4 (1020)
#endif

    for (int cy = j->row_start; cy < j->row_end; cy++) {
        const uint8_t *fu = j->fg_u + cy * cw;
        const uint8_t *fv = j->fg_v + cy * cw;
        const uint8_t *bu = j->bg_u + cy * cw;
        const uint8_t *bv = j->bg_v + cy * cw;
        uint8_t *ou = j->out_u + cy * cw;
        uint8_t *ov = j->out_v + cy * cw;

        const uint8_t *fy0 = j->fg_y + (2 * cy) * w;
        const uint8_t *fy1 = j->fg_y + (2 * cy + 1) * w;
        const uint8_t *by0 = j->bg_y + (2 * cy) * w;
        const uint8_t *by1 = j->bg_y + (2 * cy + 1) * w;
        uint8_t *oy0 = j->out_y + (2 * cy) * w;
        uint8_t *oy1 = j->out_y + (2 * cy + 1) * w;

        int cx = 0;
#if HAVE_NEON
        for (; cx + 8 <= cw; cx += 8) {
            uint8x8_t u = vld1_u8(fu + cx);
            uint8x8_t v = vld1_u8(fv + cx);
            uint8x8_t du = vabd_u8(u, v_key_u);
            uint8x8_t dv = vabd_u8(v, v_key_v);
            uint16x8_t dist2 = vmull_u8(du, du);
            dist2 = vmlal_u8(dist2, dv, dv);

            // Soft alpha: clamp((dist2 - tol_lo2) >> 2, 0, 255)
            uint16x8_t diff = vqsubq_u16(dist2, v_lo2);
            uint8x8_t alpha = vqshrn_n_u16(diff, 2);
            uint8x8_t inv_a = vsub_u8(v_255, alpha);

            // Blend U and V
            uint8x8_t bu_v = vld1_u8(bu + cx);
            uint8x8_t bv_v = vld1_u8(bv + cx);
            uint16x8_t u_mix = vmlal_u8(vmull_u8(u, alpha), bu_v, inv_a);
            uint16x8_t v_mix = vmlal_u8(vmull_u8(v, alpha), bv_v, inv_a);
            vst1_u8(ou + cx, vrshrn_n_u16(u_mix, 8));
            vst1_u8(ov + cx, vrshrn_n_u16(v_mix, 8));

            // Expand 8-wide alpha to 16-wide for Y rows
            uint8x8x2_t a_dup = vzip_u8(alpha, alpha);
            uint8x16_t a16 = vcombine_u8(a_dup.val[0], a_dup.val[1]);
            uint8x16_t inv_a16 = vsubq_u8(v_255_q, a16);

            // Row 0 Y
            uint8x16_t y0 = vld1q_u8(fy0 + 2 * cx);
            uint8x16_t b0 = vld1q_u8(by0 + 2 * cx);
            uint16x8_t y0_lo = vmlal_u8(vmull_u8(vget_low_u8(y0), vget_low_u8(a16)),
                                        vget_low_u8(b0), vget_low_u8(inv_a16));
            uint16x8_t y0_hi = vmlal_u8(vmull_u8(vget_high_u8(y0), vget_high_u8(a16)),
                                        vget_high_u8(b0), vget_high_u8(inv_a16));
            vst1q_u8(oy0 + 2 * cx, vcombine_u8(vrshrn_n_u16(y0_lo, 8), vrshrn_n_u16(y0_hi, 8)));

            // Row 1 Y
            uint8x16_t y1 = vld1q_u8(fy1 + 2 * cx);
            uint8x16_t b1 = vld1q_u8(by1 + 2 * cx);
            uint16x8_t y1_lo = vmlal_u8(vmull_u8(vget_low_u8(y1), vget_low_u8(a16)),
                                        vget_low_u8(b1), vget_low_u8(inv_a16));
            uint16x8_t y1_hi = vmlal_u8(vmull_u8(vget_high_u8(y1), vget_high_u8(a16)),
                                        vget_high_u8(b1), vget_high_u8(inv_a16));
            vst1q_u8(oy1 + 2 * cx, vcombine_u8(vrshrn_n_u16(y1_lo, 8), vrshrn_n_u16(y1_hi, 8)));
        }
#endif
        for (; cx < cw; cx++) {
            int du = (int)fu[cx] - (int)j->key_u;
            int dv = (int)fv[cx] - (int)j->key_v;
            int d2 = du * du + dv * dv;
            int a = (d2 <= j->tol_lo2) ? 0 : ((d2 - j->tol_lo2) >> 2);
            if (a > 255) a = 255;
            uint8_t au = (uint8_t)a;
            ou[cx] = blend_u8(fu[cx], bu[cx], au);
            ov[cx] = blend_u8(fv[cx], bv[cx], au);
            oy0[2 * cx]     = blend_u8(fy0[2 * cx],     by0[2 * cx],     au);
            oy0[2 * cx + 1] = blend_u8(fy0[2 * cx + 1], by0[2 * cx + 1], au);
            oy1[2 * cx]     = blend_u8(fy1[2 * cx],     by1[2 * cx],     au);
            oy1[2 * cx + 1] = blend_u8(fy1[2 * cx + 1], by1[2 * cx + 1], au);
        }
    }
}

static void *worker_fn(void *arg) {
    chroma_key_slice((const key_job_t *)arg);
    return NULL;
}

static void run_chroma_bench(int w, int h, int threads, int iters) {
    size_t y_sz = (size_t)w * h;
    size_t uv_sz = y_sz / 4;
    size_t frame_sz = y_sz + 2 * uv_sz;

    uint8_t *fg = aligned_alloc(64, frame_sz);
    uint8_t *bg = aligned_alloc(64, frame_sz);
    uint8_t *out = aligned_alloc(64, frame_sz);

    // Fill synthetic green background + subject in center
    memset(fg, 140, y_sz);
    memset(fg + y_sz, 70, uv_sz);         // green-ish U
    memset(fg + y_sz + uv_sz, 60, uv_sz); // green-ish V
    memset(bg, 100, y_sz);
    memset(bg + y_sz, 160, uv_sz);
    memset(bg + y_sz + uv_sz, 128, uv_sz);

    pthread_t tids[8];
    key_job_t jobs[8];
    int ch = h / 2;

    double t0 = now_ms();
    for (int it = 0; it < iters; it++) {
        for (int t = 0; t < threads; t++) {
            jobs[t] = (key_job_t){
                .fg_y = fg, .fg_u = fg + y_sz, .fg_v = fg + y_sz + uv_sz,
                .bg_y = bg, .bg_u = bg + y_sz, .bg_v = bg + y_sz + uv_sz,
                .out_y = out, .out_u = out + y_sz, .out_v = out + y_sz + uv_sz,
                .width = w, .height = h,
                .row_start = (ch * t) / threads,
                .row_end = (ch * (t + 1)) / threads,
                .key_u = 70, .key_v = 60,
                .tol_lo2 = 400, .tol_hi2 = 1420,
            };
        }
        if (threads == 1) {
            chroma_key_slice(&jobs[0]);
        } else {
            for (int t = 1; t < threads; t++)
                pthread_create(&tids[t], NULL, worker_fn, &jobs[t]);
            chroma_key_slice(&jobs[0]);
            for (int t = 1; t < threads; t++)
                pthread_join(tids[t], NULL);
        }
    }
    double elapsed = now_ms() - t0;
    double per_frame = elapsed / iters;
    printf("  NEON=%d | %4dx%-4d | %d thread(s) | %3d frames: %6.2f ms/frame (%6.1f fps)\n",
           HAVE_NEON, w, h, threads, iters, per_frame, 1000.0 / per_frame);

    free(fg);
    free(bg);
    free(out);
}

static void scan_v4l2_devices(void) {
    printf("=== V4L2 Devices (via sysfs, safe for usb_f_uvc) ===\n");
    for (int i = 0; i < 36; i++) {
        char path[64], name[128];
        snprintf(path, sizeof(path), "/sys/class/video4linux/video%d/name", i);
        FILE *f = fopen(path, "r");
        if (!f) continue;
        if (fgets(name, sizeof(name), f)) {
            size_t len = strlen(name);
            while (len > 0 && (name[len - 1] == '\n' || name[len - 1] == '\r'))
                name[--len] = '\0';
            printf("  /dev/video%d: %s\n", i, name);
        }
        fclose(f);
    }
    fflush(stdout);
}

static void bench_v4l2_mjpeg_encode(const char *dev, int w, int h, int frames, int include_neon) {
    int fd = open(dev, O_RDWR);
    if (fd < 0) {
        printf("  M2M %s %dx%d: open failed (%s)\n", dev, w, h, strerror(errno));
        return;
    }

    struct v4l2_format out_fmt = {0};
    out_fmt.type = V4L2_BUF_TYPE_VIDEO_OUTPUT_MPLANE;
    out_fmt.fmt.pix_mp.width = w;
    out_fmt.fmt.pix_mp.height = h;
    out_fmt.fmt.pix_mp.pixelformat = V4L2_PIX_FMT_YUV420;
    out_fmt.fmt.pix_mp.field = V4L2_FIELD_NONE;
    out_fmt.fmt.pix_mp.num_planes = 1;
    if (ioctl(fd, VIDIOC_S_FMT, &out_fmt) < 0) {
        printf("  M2M %s %dx%d: S_FMT OUTPUT_MPLANE failed (%s)\n", dev, w, h, strerror(errno));
        close(fd);
        return;
    }

    struct v4l2_format cap_fmt = {0};
    cap_fmt.type = V4L2_BUF_TYPE_VIDEO_CAPTURE_MPLANE;
    cap_fmt.fmt.pix_mp.width = w;
    cap_fmt.fmt.pix_mp.height = h;
    cap_fmt.fmt.pix_mp.pixelformat = V4L2_PIX_FMT_MJPEG;
    cap_fmt.fmt.pix_mp.field = V4L2_FIELD_NONE;
    cap_fmt.fmt.pix_mp.num_planes = 1;
    if (ioctl(fd, VIDIOC_S_FMT, &cap_fmt) < 0) {
        printf("  M2M %s %dx%d: S_FMT CAPTURE_MPLANE failed (%s)\n", dev, w, h, strerror(errno));
        close(fd);
        return;
    }

    struct v4l2_requestbuffers req_out = {0};
    req_out.count = 2;
    req_out.type = V4L2_BUF_TYPE_VIDEO_OUTPUT_MPLANE;
    req_out.memory = V4L2_MEMORY_MMAP;
    if (ioctl(fd, VIDIOC_REQBUFS, &req_out) < 0) {
        printf("  M2M %s %dx%d: REQBUFS OUT failed (%s)\n", dev, w, h, strerror(errno));
        close(fd);
        return;
    }

    struct v4l2_requestbuffers req_cap = {0};
    req_cap.count = 2;
    req_cap.type = V4L2_BUF_TYPE_VIDEO_CAPTURE_MPLANE;
    req_cap.memory = V4L2_MEMORY_MMAP;
    if (ioctl(fd, VIDIOC_REQBUFS, &req_cap) < 0) {
        printf("  M2M %s %dx%d: REQBUFS CAP failed (%s)\n", dev, w, h, strerror(errno));
        close(fd);
        return;
    }

    void *out_ptr[2] = {0}, *cap_ptr[2] = {0};
    size_t out_len[2] = {0}, cap_len[2] = {0};

    for (unsigned i = 0; i < req_out.count; i++) {
        struct v4l2_plane p = {0};
        struct v4l2_buffer b = {0};
        b.type = V4L2_BUF_TYPE_VIDEO_OUTPUT_MPLANE;
        b.memory = V4L2_MEMORY_MMAP;
        b.index = i;
        b.length = 1;
        b.m.planes = &p;
        ioctl(fd, VIDIOC_QUERYBUF, &b);
        out_len[i] = p.length;
        out_ptr[i] = mmap(NULL, p.length, PROT_READ | PROT_WRITE, MAP_SHARED, fd, p.m.mem_offset);
    }
    for (unsigned i = 0; i < req_cap.count; i++) {
        struct v4l2_plane p = {0};
        struct v4l2_buffer b = {0};
        b.type = V4L2_BUF_TYPE_VIDEO_CAPTURE_MPLANE;
        b.memory = V4L2_MEMORY_MMAP;
        b.index = i;
        b.length = 1;
        b.m.planes = &p;
        ioctl(fd, VIDIOC_QUERYBUF, &b);
        cap_len[i] = p.length;
        cap_ptr[i] = mmap(NULL, p.length, PROT_READ | PROT_WRITE, MAP_SHARED, fd, p.m.mem_offset);
    }

    // Prepare synthetic fg/bg YUV420 buffers with stride matching out_fmt
    int stride = out_fmt.fmt.pix_mp.plane_fmt[0].bytesperline;
    size_t y_sz = (size_t)stride * h;
    size_t uv_sz = (size_t)(stride / 2) * (h / 2);
    size_t frame_sz = out_len[0];
    if (y_sz + 2 * uv_sz > frame_sz) {
        printf("  M2M %s %dx%d: unexpected buffer size %zu < %zu\n", dev, w, h, frame_sz, y_sz + 2 * uv_sz);
        goto cleanup;
    }

    uint8_t *fg = aligned_alloc(64, frame_sz);
    uint8_t *bg = aligned_alloc(64, frame_sz);
    memset(fg, 0, frame_sz);
    memset(bg, 0, frame_sz);
    // Fill with non-trivial gradient so JPEG encoder does real work
    for (size_t i = 0; i < y_sz; i++) {
        fg[i] = (uint8_t)((i * 3 + (i / stride) * 7) & 0xff);
        bg[i] = (uint8_t)(((i ^ (i >> 4)) * 5) & 0xff);
    }
    memset(fg + y_sz, 70, uv_sz);
    memset(fg + y_sz + uv_sz, 60, uv_sz);
    memset(bg + y_sz, 160, uv_sz);
    memset(bg + y_sz + uv_sz, 110, uv_sz);

    // Pre-fill mmap output buffers once for pure-encode test
    for (unsigned i = 0; i < req_out.count; i++) {
        memcpy(out_ptr[i], fg, frame_sz);
    }

    enum v4l2_buf_type t_out = V4L2_BUF_TYPE_VIDEO_OUTPUT_MPLANE;
    enum v4l2_buf_type t_cap = V4L2_BUF_TYPE_VIDEO_CAPTURE_MPLANE;
    if (ioctl(fd, VIDIOC_STREAMON, &t_out) < 0 || ioctl(fd, VIDIOC_STREAMON, &t_cap) < 0) {
        printf("  M2M %s %dx%d: STREAMON failed (%s)\n", dev, w, h, strerror(errno));
        goto cleanup;
    }

    size_t total_bytes = 0;
    int valid_jpeg = 0;
    double t0 = 0.0;
    int warmup = 5;

    for (int f = 0; f < frames + warmup; f++) {
        if (f == warmup) t0 = now_ms();
        unsigned idx = f & 1;

        if (include_neon) {
            uint8_t *dst = (uint8_t *)out_ptr[idx];
            key_job_t job = {
                .fg_y = fg, .fg_u = fg + y_sz, .fg_v = fg + y_sz + uv_sz,
                .bg_y = bg, .bg_u = bg + y_sz, .bg_v = bg + y_sz + uv_sz,
                .out_y = dst, .out_u = dst + y_sz, .out_v = dst + y_sz + uv_sz,
                .width = stride, .height = h,
                .row_start = 0, .row_end = h / 2,
                .key_u = 70, .key_v = 60,
                .tol_lo2 = 400, .tol_hi2 = 1420,
            };
            chroma_key_slice(&job);
        }

        struct v4l2_plane po = {0}, pc = {0};
        struct v4l2_buffer bo = {0}, bc = {0};

        po.bytesused = frame_sz;
        po.length = out_len[idx];
        bo.type = t_out;
        bo.memory = V4L2_MEMORY_MMAP;
        bo.index = idx;
        bo.length = 1;
        bo.m.planes = &po;

        pc.length = cap_len[idx];
        bc.type = t_cap;
        bc.memory = V4L2_MEMORY_MMAP;
        bc.index = idx;
        bc.length = 1;
        bc.m.planes = &pc;

        if (ioctl(fd, VIDIOC_QBUF, &bc) < 0 || ioctl(fd, VIDIOC_QBUF, &bo) < 0) {
            printf("  M2M %s %dx%d: QBUF failed at frame %d (%s)\n", dev, w, h, f, strerror(errno));
            break;
        }
        if (ioctl(fd, VIDIOC_DQBUF, &bc) < 0 || ioctl(fd, VIDIOC_DQBUF, &bo) < 0) {
            printf("  M2M %s %dx%d: DQBUF failed at frame %d (%s)\n", dev, w, h, f, strerror(errno));
            break;
        }

        if (f >= warmup) {
            total_bytes += pc.bytesused;
            uint8_t *jpg = (uint8_t *)cap_ptr[idx];
            if (pc.bytesused > 2 && jpg[0] == 0xFF && jpg[1] == 0xD8) valid_jpeg++;
        }
    }

    double dt = now_ms() - t0;
    double per_frame = dt / frames;
    printf("  %-22s | %4dx%-4d (stride=%d) | %6.2f ms/frame (%5.1f fps) | avg JPEG=%5.1f KB | valid=%d/%d\n",
           include_neon ? "NEON(1t)+HW MJPG" : "HW MJPG only",
           w, h, stride, per_frame, 1000.0 / per_frame,
           (total_bytes / (double)frames) / 1024.0, valid_jpeg, frames);
    fflush(stdout);

    ioctl(fd, VIDIOC_STREAMOFF, &t_out);
    ioctl(fd, VIDIOC_STREAMOFF, &t_cap);

cleanup:
    free(fg);
    free(bg);
    for (unsigned i = 0; i < req_out.count; i++)
        if (out_ptr[i] && out_ptr[i] != MAP_FAILED) munmap(out_ptr[i], out_len[i]);
    for (unsigned i = 0; i < req_cap.count; i++)
        if (cap_ptr[i] && cap_ptr[i] != MAP_FAILED) munmap(cap_ptr[i], cap_len[i]);
    close(fd);
}

static void bench_v4l2_capture(const char *dev, int w, int h, int frames) {
    int fd = open(dev, O_RDWR);
    if (fd < 0) {
        printf("  Capture %s %dx%d: open failed (%s)\n", dev, w, h, strerror(errno));
        return;
    }

    struct v4l2_format fmt = {0};
    fmt.type = V4L2_BUF_TYPE_VIDEO_CAPTURE;
    fmt.fmt.pix.width = w;
    fmt.fmt.pix.height = h;
    fmt.fmt.pix.pixelformat = V4L2_PIX_FMT_YUV420;
    fmt.fmt.pix.field = V4L2_FIELD_NONE;
    if (ioctl(fd, VIDIOC_S_FMT, &fmt) < 0) {
        printf("  Capture %s %dx%d YUV420: S_FMT failed (%s)\n", dev, w, h, strerror(errno));
        close(fd);
        return;
    }

    struct v4l2_requestbuffers req = {0};
    req.count = 4;
    req.type = V4L2_BUF_TYPE_VIDEO_CAPTURE;
    req.memory = V4L2_MEMORY_MMAP;
    if (ioctl(fd, VIDIOC_REQBUFS, &req) < 0) {
        printf("  Capture %s %dx%d: REQBUFS failed (%s)\n", dev, w, h, strerror(errno));
        close(fd);
        return;
    }

    void *bufs[4] = {0};
    size_t lens[4] = {0};
    for (unsigned i = 0; i < req.count; i++) {
        struct v4l2_buffer b = {0};
        b.type = req.type;
        b.memory = V4L2_MEMORY_MMAP;
        b.index = i;
        ioctl(fd, VIDIOC_QUERYBUF, &b);
        lens[i] = b.length;
        bufs[i] = mmap(NULL, b.length, PROT_READ | PROT_WRITE, MAP_SHARED, fd, b.m.offset);
        ioctl(fd, VIDIOC_QBUF, &b);
    }

    enum v4l2_buf_type type = V4L2_BUF_TYPE_VIDEO_CAPTURE;
    if (ioctl(fd, VIDIOC_STREAMON, &type) < 0) {
        printf("  Capture %s %dx%d: STREAMON failed (%s)\n", dev, w, h, strerror(errno));
        close(fd);
        return;
    }

    // Warmup 5 frames
    for (int i = 0; i < 5; i++) {
        struct v4l2_buffer b = {0};
        b.type = type;
        b.memory = V4L2_MEMORY_MMAP;
        if (ioctl(fd, VIDIOC_DQBUF, &b) == 0) ioctl(fd, VIDIOC_QBUF, &b);
    }

    double t0 = now_ms();
    int got = 0;
    for (int i = 0; i < frames; i++) {
        struct v4l2_buffer b = {0};
        b.type = type;
        b.memory = V4L2_MEMORY_MMAP;
        if (ioctl(fd, VIDIOC_DQBUF, &b) < 0) break;
        got++;
        ioctl(fd, VIDIOC_QBUF, &b);
    }
    double dt = now_ms() - t0;
    printf("  Capture %s %dx%d YUV420 (actual %dx%d, bytes=%u): %d frames in %.1f ms (%.1f fps)\n",
           dev, w, h, fmt.fmt.pix.width, fmt.fmt.pix.height, fmt.fmt.pix.sizeimage,
           got, dt, got * 1000.0 / dt);

    ioctl(fd, VIDIOC_STREAMOFF, &type);
    for (unsigned i = 0; i < req.count; i++)
        if (bufs[i] && bufs[i] != MAP_FAILED) munmap(bufs[i], lens[i]);
    close(fd);
}

int main(int argc, char **argv) {
    int do_capture = 0;
    for (int i = 1; i < argc; i++) {
        if (strcmp(argv[i], "--capture") == 0) do_capture = 1;
    }

    printf("Pi 4 Greenscreen Benchmark (NEON=%d)\n", HAVE_NEON);
    printf("Initial SoC Temp: %.1f C\n\n", read_temp_c());

    scan_v4l2_devices();

    printf("\n=== Chroma-Key YUV420 Benchmark (soft-edge blend) ===\n");
    run_chroma_bench(1280, 720, 1, 100);
    run_chroma_bench(1280, 720, 2, 100);
    run_chroma_bench(1280, 720, 4, 100);
    run_chroma_bench(1920, 1080, 1, 100);
    run_chroma_bench(1920, 1080, 2, 100);
    run_chroma_bench(1920, 1080, 4, 100);

    printf("\n=== Hardware MJPEG Encode Benchmark (/dev/video11) ===\n");
    bench_v4l2_mjpeg_encode("/dev/video11", 1280, 720, 60, 0);
    bench_v4l2_mjpeg_encode("/dev/video11", 1280, 720, 60, 1);
    bench_v4l2_mjpeg_encode("/dev/video11", 1920, 1080, 60, 0);
    bench_v4l2_mjpeg_encode("/dev/video11", 1920, 1080, 60, 1);

    if (do_capture) {
        printf("\n=== Live /dev/video0 YUV420 Capture Benchmark ===\n");
        bench_v4l2_capture("/dev/video0", 1280, 720, 60);
        bench_v4l2_capture("/dev/video0", 1920, 1080, 60);
    }

    printf("\nFinal SoC Temp: %.1f C\n", read_temp_c());
    return 0;
}
