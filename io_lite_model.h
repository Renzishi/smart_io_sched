#ifndef IO_LITE_MODEL_H
#define IO_LITE_MODEL_H
typedef long long io_lite_s64;
typedef unsigned int io_lite_u32;
enum {
    IO_LITE_ISSUER_IS_OBSERVED_BINDER_SERVER = 0,
    IO_LITE_MAIN_BINDER_PENDING_SEEN = 1,
    IO_LITE_MAIN_STATE_AGE_US = 2,
    IO_LITE_ISSUER_IS_APP = 3,
    IO_LITE_TAG_BUSY = 4,
    IO_LITE_CPU = 5,
    IO_LITE_BYTES = 6,
    IO_LITE_RQ_NR_PHYS_SEGMENTS = 7,
    IO_LITE_FEATURE_COUNT = 8
};
struct io_lite_input {
    io_lite_s64 value[IO_LITE_FEATURE_COUNT];
    io_lite_u32 present_mask;
};
struct io_lite_features {
    io_lite_s64 main_state_age_us;
    io_lite_u32 binder_server;
    io_lite_u32 binder_pending;
    io_lite_u32 issuer_is_app;
    io_lite_u32 tag_busy;
    io_lite_u32 cpu;
    io_lite_u32 bytes;
    io_lite_u32 phys_segments;
};
#if defined(_WIN32) && !defined(__KERNEL__)
#define IO_LITE_API __declspec(dllexport)
#else
#define IO_LITE_API
#endif
IO_LITE_API io_lite_s64 io_lite_margin_q40(const struct io_lite_input *input);
IO_LITE_API int io_lite_predict(const struct io_lite_input *input);
IO_LITE_API int io_lite_predict_features(const struct io_lite_features *features);
#endif
