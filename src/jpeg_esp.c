#include "py/runtime.h"
#include "py/obj.h"
#include "esp_jpeg_common.h"
#include "esp_jpeg_dec.h"
#include "esp_jpeg_enc.h"
#include "esp_jpeg_version.h"
#include "sdkconfig.h"

// Helper functions
static int jpeg_get_format_code(const char *format_str) {
    if (strcmp(format_str, "RGB565_BE") == 0) {
        return JPEG_PIXEL_FORMAT_RGB565_BE;
    } else if (strcmp(format_str, "RGB565_LE") == 0) {
        return JPEG_PIXEL_FORMAT_RGB565_LE;
    } else if (strcmp(format_str, "CbYCrY") == 0) {
        return JPEG_PIXEL_FORMAT_CbYCrY;
    } else if (strcmp(format_str, "RGB888") == 0) {
        return JPEG_PIXEL_FORMAT_RGB888;
    } else if (strcmp(format_str, "GRAY") == 0) {
        return JPEG_PIXEL_FORMAT_GRAY;
    } else if (strcmp(format_str, "RGBA") == 0) {
        return JPEG_PIXEL_FORMAT_RGBA;
    } else if (strcmp(format_str, "YCbYCr") == 0) {
        return JPEG_PIXEL_FORMAT_YCbYCr;
    } else if (strcmp(format_str, "YCbY2YCrY2") == 0) {
        return JPEG_PIXEL_FORMAT_YCbY2YCrY2;
    } else {
        mp_raise_msg_varg(&mp_type_ValueError, MP_ERROR_TEXT("Format %s not supported"), format_str);
    }
}

static int jpeg_get_rotation_code(int rotation) {
    if (rotation == 0) {
        return JPEG_ROTATE_0D;
    } else if (rotation == 90) {
        return JPEG_ROTATE_90D;
    } else if (rotation == 180) {
        return JPEG_ROTATE_180D;
    } else if (rotation == 270) {
        return JPEG_ROTATE_270D;
    } else {
        mp_raise_ValueError(MP_ERROR_TEXT("rotation must be 0, 90, 180 or 270"));
    }
}

// The driver stores resolutions as uint16_t
static uint16_t jpeg_get_resolution(mp_int_t value) {
    if (value < 0 || value > UINT16_MAX) {
        mp_raise_ValueError(MP_ERROR_TEXT("width or height out of range"));
    }
    return (uint16_t)value;
}

static __attribute__((noreturn)) void jpeg_err_to_mp_exception(jpeg_error_t err, const char *msg) {
    switch (err) {
        case JPEG_ERR_OK:
            mp_raise_msg(&mp_type_RuntimeError, MP_ERROR_TEXT(msg));
            break;
        case JPEG_ERR_INVALID_PARAM:
            mp_raise_msg_varg(&mp_type_ValueError, MP_ERROR_TEXT("%s: Invalid argument"), msg);
            break;
        case JPEG_ERR_NO_MEM:
            mp_raise_msg_varg(&mp_type_MemoryError, MP_ERROR_TEXT("%s: Out of memory"), msg);
            break;
        case JPEG_ERR_BAD_DATA:
            mp_raise_msg_varg(&mp_type_ValueError, MP_ERROR_TEXT("%s: Data error"), msg);
            break;
        case JPEG_ERR_NO_MORE_DATA:
            mp_raise_msg_varg(&mp_type_ValueError, MP_ERROR_TEXT("%s: Input data not enough"), msg);
            break;
        case JPEG_ERR_UNSUPPORT_FMT:
            mp_raise_msg_varg(&mp_type_ValueError, MP_ERROR_TEXT("%s: Format not supported"), msg);
            break;
        case JPEG_ERR_UNSUPPORT_STD:
            mp_raise_msg_varg(&mp_type_ValueError, MP_ERROR_TEXT("%s: JPEG standard not supported"), msg);
            break;
        case JPEG_ERR_FAIL:
            mp_raise_msg_varg(&mp_type_RuntimeError, MP_ERROR_TEXT("%s: Internal JPEG library error"), msg);
            break;
        default:
            mp_raise_msg_varg(&mp_type_RuntimeError, MP_ERROR_TEXT("%s: Unknown error: %d"), msg, err);
            break;
    }
}

// type and structure for the JPEG decoder object
extern const mp_obj_type_t mp_jpeg_decoder_type;

typedef struct _jpeg_decoder_obj_t {
    mp_obj_base_t base;
    jpeg_dec_handle_t handle;
    jpeg_dec_io_t io;
    jpeg_dec_config_t config;
    jpeg_dec_header_info_t out_info;
    mp_obj_t jpeg_data;  // input of the current round, referenced so that its address is not reused meanwhile
    uint8_t *outbuf;     // output buffer of decode(), allocated on first use
    int outbuf_size;     // allocated size of outbuf
    int block_size;      // output size of a block, or of the image without block mode. The last block can be smaller
    int block_pos;       // position of the current block
    int block_counts;    // total number of blocks, 0 if there is no parsed image
    bool return_bytes;   // whether to return bytes or a memoryview
} jpeg_decoder_obj_t;

// Constructor function for the JPEG decoder object
static mp_obj_t jpeg_decoder_make_new(const mp_obj_type_t *type, size_t n_args, size_t n_kw, const mp_obj_t *args) {
    static const mp_arg_t allowed_args[] = {
        { MP_QSTR_rotation, MP_ARG_KW_ONLY | MP_ARG_INT, {.u_int = 0} },
        { MP_QSTR_pixel_format, MP_ARG_KW_ONLY | MP_ARG_OBJ, {.u_obj = mp_const_none} },
        { MP_QSTR_block, MP_ARG_KW_ONLY | MP_ARG_BOOL, {.u_bool = false} },
        { MP_QSTR_scale_width, MP_ARG_KW_ONLY | MP_ARG_INT, {.u_int = 0} },
        { MP_QSTR_scale_height, MP_ARG_KW_ONLY | MP_ARG_INT, {.u_int = 0} },
        { MP_QSTR_clipper_width, MP_ARG_KW_ONLY | MP_ARG_INT, {.u_int = 0} },
        { MP_QSTR_clipper_height, MP_ARG_KW_ONLY | MP_ARG_INT, {.u_int = 0} },
        { MP_QSTR_return_bytes, MP_ARG_KW_ONLY | MP_ARG_BOOL, {.u_bool = false} },
    };
    enum { ARG_rotation, ARG_pixel_format, ARG_block, ARG_scale_width, ARG_scale_height, ARG_clipper_width, ARG_clipper_height, ARG_return_bytes };
    mp_arg_val_t parsed_args[MP_ARRAY_SIZE(allowed_args)];
    mp_arg_parse_all_kw_array(n_args, n_kw, args, MP_ARRAY_SIZE(allowed_args), allowed_args, parsed_args);
    
    jpeg_decoder_obj_t *self = mp_obj_malloc_with_finaliser(jpeg_decoder_obj_t, &mp_jpeg_decoder_type);
    // Set everything the finaliser uses before anything can raise
    self->handle = NULL;
    self->outbuf = NULL;
    self->outbuf_size = 0;
    self->block_size = 0;
    self->block_pos = 0;
    self->block_counts = 0;
    self->jpeg_data = mp_const_none;
    memset(&self->io, 0, sizeof(self->io));

    self->config = (jpeg_dec_config_t)DEFAULT_JPEG_DEC_CONFIG();
    self->config.block_enable = parsed_args[ARG_block].u_bool;
    self->config.rotate = jpeg_get_rotation_code(parsed_args[ARG_rotation].u_int);
    if (parsed_args[ARG_pixel_format].u_obj != mp_const_none) {
        self->config.output_type = jpeg_get_format_code(mp_obj_str_get_str(parsed_args[ARG_pixel_format].u_obj));
    }
    // 0 disables scaling or clipping in that direction
    self->config.scale.width = jpeg_get_resolution(parsed_args[ARG_scale_width].u_int);
    self->config.scale.height = jpeg_get_resolution(parsed_args[ARG_scale_height].u_int);
    self->config.clipper.width = jpeg_get_resolution(parsed_args[ARG_clipper_width].u_int);
    self->config.clipper.height = jpeg_get_resolution(parsed_args[ARG_clipper_height].u_int);

    if (self->config.block_enable) {
        if (self->config.rotate != JPEG_ROTATE_0D) {
            mp_raise_msg(&mp_type_ValueError, MP_ERROR_TEXT("Block decoding is only supported for rotation 0"));
        }
        if (self->config.scale.width != 0 || self->config.scale.height != 0) {
            mp_raise_msg(&mp_type_ValueError, MP_ERROR_TEXT("Block decoding does not support scaling"));
        }
        if (self->config.clipper.width != 0 || self->config.clipper.height != 0) {
            mp_raise_msg(&mp_type_ValueError, MP_ERROR_TEXT("Block decoding does not support clipping"));
        }
    }

    self->return_bytes = parsed_args[ARG_return_bytes].u_bool;

    jpeg_error_t ret = jpeg_dec_open(&self->config, &self->handle);
    if (ret != JPEG_ERR_OK) {
        jpeg_err_to_mp_exception(ret, "Failed to initialize JPEG decoder object");
    }
    return MP_OBJ_FROM_PTR(self);
}

// Forget the current image, so that the next call parses its input again
static void jpeg_decoder_reset(jpeg_decoder_obj_t *self) {
    self->block_pos = 0;
    self->block_counts = 0;
    self->jpeg_data = mp_const_none;
}

// Parse the header of the image, unless jpeg_data is the image whose blocks are being decoded.
static jpeg_decoder_obj_t *jpeg_decoder_prepare(mp_obj_t self_in, mp_obj_t jpeg_data) {
    jpeg_decoder_obj_t *self = MP_OBJ_TO_PTR(self_in);
    if (self->handle == NULL) {
        mp_raise_ValueError(MP_ERROR_TEXT("Decoder is closed"));
    }
    mp_buffer_info_t bufinfo;
    mp_get_buffer_raise(jpeg_data, &bufinfo, MP_BUFFER_READ);

    // Blocks left to decode? Otherwise always parse: the content of the buffer can have changed
    if (self->block_pos > 0 && self->block_pos < self->block_counts
        && self->io.inbuf == (uint8_t *)bufinfo.buf && self->io.inbuf_len == (int)bufinfo.len) {
        return self;
    }

    // A failure below must not leave a half prepared image behind
    jpeg_decoder_reset(self);
    self->io.inbuf = (uint8_t *)bufinfo.buf;
    self->io.inbuf_len = bufinfo.len;

    jpeg_error_t ret = jpeg_dec_parse_header(self->handle, &self->io, &self->out_info);
    if (ret != JPEG_ERR_OK) {
        jpeg_err_to_mp_exception(ret, "JPEG header parsing failed");
    }

    ret = jpeg_dec_get_outbuf_len(self->handle, &self->block_size);
    if (ret != JPEG_ERR_OK || self->block_size <= 0) {
        jpeg_err_to_mp_exception(ret, "Failed to get output buffer size");
    }

    int block_counts = 0;
    ret = jpeg_dec_get_process_count(self->handle, &block_counts);
    if (ret != JPEG_ERR_OK || block_counts <= 0) {
        jpeg_err_to_mp_exception(ret, "Failed to get process count");
    }
    self->block_counts = block_counts;
    self->jpeg_data = jpeg_data;
    return self;
}

// Decode the next block (the whole image without block mode) to outbuf
static void jpeg_decoder_process(jpeg_decoder_obj_t *self, uint8_t *outbuf) {
    self->io.outbuf = outbuf;
    jpeg_error_t ret = jpeg_dec_process(self->handle, &self->io);
    if (ret != JPEG_ERR_OK) {
        jpeg_decoder_reset(self);
        jpeg_err_to_mp_exception(ret, "JPEG decoding failed");
    }
    self->block_pos++;
    if (self->block_pos >= self->block_counts) {
        self->jpeg_data = mp_const_none;
    }
}

static size_t jpeg_decoder_line_size(jpeg_decoder_obj_t *self) {
    return (size_t)self->out_info.width * (self->config.output_type == JPEG_PIXEL_FORMAT_RGB888 ? 3 : 2);
}

static mp_obj_t jpeg_decoder_get_img_info(mp_obj_t self_in, mp_obj_t jpeg_data) {
    jpeg_decoder_obj_t *self = jpeg_decoder_prepare(self_in, jpeg_data);
    mp_obj_t list = mp_obj_new_list(0, NULL);
    mp_obj_list_append(list, mp_obj_new_int(self->out_info.width));
    mp_obj_list_append(list, mp_obj_new_int(self->out_info.height));
    if (self->config.block_enable) {
        mp_obj_list_append(list, mp_obj_new_int(self->block_counts));
        mp_obj_list_append(list, mp_obj_new_int(self->block_size / jpeg_decoder_line_size(self)));
    }
    return list;
}
static MP_DEFINE_CONST_FUN_OBJ_2(jpeg_decoder_get_img_info_obj, jpeg_decoder_get_img_info);

// decode_into(self, jpeg_data, out_buffer, *, blocks=0) -> bool
//
// blocks semantics (only relevant in block mode):
// - blocks=0 (default): FULL; continue from current progress until one full frame is completed
// - blocks>0: STEP; decode up to `blocks` blocks from current progress (or finish the frame earlier)
// - blocks<0: ValueError
//
// Return value:
// - True  : this call completes one full decode round (framebuffer is ready)
// - False : not finished yet (only possible when block=True and blocks>0 and remaining>blocks)
//
// Behavior: auto-rewind
// - After a round is completed, the next call parses its input again and starts a new round, also with the same jpeg_data
static mp_obj_t jpeg_decoder_decode_into(size_t n_args, const mp_obj_t *pos_args, mp_map_t *kw_args) {
    enum { ARG_blocks };
    static const mp_arg_t allowed_args[] = {
        { MP_QSTR_blocks, MP_ARG_KW_ONLY | MP_ARG_INT, {.u_int = 0} }, // default FULL
    };
    mp_arg_val_t parsed[MP_ARRAY_SIZE(allowed_args)];
    mp_arg_parse_all(n_args - 3, pos_args + 3, kw_args, MP_ARRAY_SIZE(allowed_args), allowed_args, parsed);

    mp_int_t blocks = parsed[ARG_blocks].u_int;
    if (blocks < 0) {
        mp_raise_ValueError(MP_ERROR_TEXT("blocks must be >= 0"));
    }
    mp_buffer_info_t bufinfo;
    mp_get_buffer_raise(pos_args[2], &bufinfo, MP_BUFFER_WRITE);
    #if CONFIG_IDF_TARGET_ESP32S3
    // The SIMD code of the ESP32-S3 needs an aligned output, the driver rejects anything else
    if (((uintptr_t)bufinfo.buf & 0x0F) != 0) {
        mp_raise_ValueError(MP_ERROR_TEXT("Buffer must be 16-byte aligned"));
    }
    #endif

    jpeg_decoder_obj_t *self = jpeg_decoder_prepare(pos_args[0], pos_args[1]);

    // The last block can be smaller than the others, so use the size of the image
    size_t need = jpeg_decoder_line_size(self) * self->out_info.height;
    if (bufinfo.len < need) {
        mp_raise_msg_varg(&mp_type_ValueError, MP_ERROR_TEXT("Buffer too small: need %d bytes, got %d"),
            (int)need, (int)bufinfo.len);
    }

    mp_int_t todo = self->block_counts - self->block_pos;
    if (blocks > 0 && blocks < todo) {
        todo = blocks;
    }
    while (todo-- > 0) {
        jpeg_decoder_process(self, (uint8_t *)bufinfo.buf + (size_t)self->block_pos * self->block_size);
    }
    return mp_obj_new_bool(self->block_pos >= self->block_counts);
}
static MP_DEFINE_CONST_FUN_OBJ_KW(jpeg_decoder_decode_into_obj, 3, jpeg_decoder_decode_into);

// Decode the next block, or the whole image without block mode. Starts again after the last block.
static mp_obj_t jpeg_decoder_decode(mp_obj_t self_in, mp_obj_t jpeg_data) {
    jpeg_decoder_obj_t *self = jpeg_decoder_prepare(self_in, jpeg_data);

    // Reuse the output buffer if the size is the same
    if (self->outbuf_size != self->block_size) {
        jpeg_free_align(self->outbuf);
        self->outbuf_size = 0;
        self->outbuf = jpeg_calloc_align(self->block_size, 16);
        if (self->outbuf == NULL) {
            mp_raise_msg(&mp_type_MemoryError, MP_ERROR_TEXT("Failed to allocate output buffer"));
        }
        self->outbuf_size = self->block_size;
    }

    jpeg_decoder_process(self, self->outbuf);

    if (self->return_bytes) {
        return mp_obj_new_bytes(self->outbuf, self->io.out_size);
    }
    return mp_obj_new_memoryview(MP_BUFFER_READ, self->io.out_size, self->outbuf);
}
static MP_DEFINE_CONST_FUN_OBJ_2(jpeg_decoder_decode_obj, jpeg_decoder_decode);

// `__del__()` method
static mp_obj_t jpeg_decoder_del(mp_obj_t self_in) {
    jpeg_decoder_obj_t *self = MP_OBJ_TO_PTR(self_in);
    if (self->handle) {
        jpeg_dec_close(self->handle);
        self->handle = NULL;
    }
    if (self->outbuf) {
        jpeg_free_align(self->outbuf);
        self->outbuf = NULL;
        self->outbuf_size = 0;
    }
    jpeg_decoder_reset(self);
    return mp_const_none;
}
static MP_DEFINE_CONST_FUN_OBJ_1(jpeg_decoder_del_obj, jpeg_decoder_del);

// `__exit__(exc_type, exc_value, traceback)` method
static mp_obj_t jpeg_decoder_exit(size_t n_args, const mp_obj_t *args) {
    return jpeg_decoder_del(args[0]);
}
static MP_DEFINE_CONST_FUN_OBJ_VAR_BETWEEN(jpeg_decoder_exit_obj, 4, 4, jpeg_decoder_exit);

static const mp_rom_map_elem_t jpeg_decoder_locals_dict_table[] = {
    {MP_ROM_QSTR(MP_QSTR_decode), MP_ROM_PTR(&jpeg_decoder_decode_obj)},
    {MP_ROM_QSTR(MP_QSTR_decode_into), MP_ROM_PTR(&jpeg_decoder_decode_into_obj)},
    {MP_ROM_QSTR(MP_QSTR_get_img_info), MP_ROM_PTR(&jpeg_decoder_get_img_info_obj)},
    {MP_ROM_QSTR(MP_QSTR___del__), MP_ROM_PTR(&jpeg_decoder_del_obj)},
    {MP_ROM_QSTR(MP_QSTR___enter__), MP_ROM_PTR(&mp_identity_obj)},
    {MP_ROM_QSTR(MP_QSTR___exit__), MP_ROM_PTR(&jpeg_decoder_exit_obj)},
};

static MP_DEFINE_CONST_DICT(jpeg_decoder_locals_dict, jpeg_decoder_locals_dict_table);

MP_DEFINE_CONST_OBJ_TYPE(
    mp_jpeg_decoder_type,
    MP_QSTR_Decoder,
    MP_TYPE_FLAG_NONE,
    make_new, jpeg_decoder_make_new,
    locals_dict, &jpeg_decoder_locals_dict
);

// Encoder object

// type structure for the JPEG encoder object
extern const mp_obj_type_t mp_jpeg_encoder_type;

typedef struct _jpeg_encoder_obj_t {
    mp_obj_base_t base;
    jpeg_enc_handle_t jpeg_enc;
    jpeg_enc_config_t config;
    uint8_t *workbuf;
    int workbuf_size;
} jpeg_encoder_obj_t;

// Upper limit for the size of an encoded image.
//
// jpeg_enc_process() ignores the size of the output buffer and writes beyond its end if the JPEG is larger, so the
// buffer has to be large enough for any content. The limits are calculated for 4:2:0 subsampling, the quantization and
// Huffman tables of the driver and blocks with the highest possible contrast. Noise with full contrast reaches up to 63%.
static size_t jpeg_encoder_max_size(uint16_t width, uint16_t height, int quality) {
    static const struct { uint8_t quality; uint16_t bytes_per_100px; } limits[] = {
        {40, 112}, {60, 136}, {70, 150}, {80, 170}, {85, 187}, {90, 212}, {95, 278}, {98, 355}, {100, 484},
    };
    size_t i = 0;
    while (limits[i].quality < quality) {
        i++;
    }
    // Images are encoded in units of 16x16 pixels. The header needs 623 bytes
    uint64_t pixels = (uint64_t)((width + 15) & ~15) * ((height + 15) & ~15);
    uint64_t size = pixels * limits[i].bytes_per_100px / 100 + 1024;
    if (size > INT_MAX) {
        mp_raise_ValueError(MP_ERROR_TEXT("Image too large"));
    }
    return (size_t)size;
}

// Constructor function for the JPEG encoder object
static mp_obj_t jpeg_encoder_make_new(const mp_obj_type_t *type, size_t n_args, size_t n_kw, const mp_obj_t *args) {
    static const mp_arg_t allowed_args[] = {
        { MP_QSTR_height, MP_ARG_REQUIRED | MP_ARG_INT, {.u_int = 0} },
        { MP_QSTR_width, MP_ARG_REQUIRED | MP_ARG_INT, {.u_int = 0} },
        { MP_QSTR_pixel_format, MP_ARG_REQUIRED | MP_ARG_OBJ, {.u_obj = mp_const_none} },
        { MP_QSTR_quality, MP_ARG_KW_ONLY | MP_ARG_INT, {.u_int = 90} },
        { MP_QSTR_rotation, MP_ARG_KW_ONLY | MP_ARG_INT, {.u_int = 0} },
    };

    mp_arg_val_t parsed_args[MP_ARRAY_SIZE(allowed_args)];
    mp_arg_parse_all_kw_array(n_args, n_kw, args, MP_ARRAY_SIZE(allowed_args), allowed_args, parsed_args);

    jpeg_encoder_obj_t *self = mp_obj_malloc_with_finaliser(jpeg_encoder_obj_t, &mp_jpeg_encoder_type);
    // Set everything the finaliser uses before anything can raise
    self->jpeg_enc = NULL;
    self->workbuf = NULL;

    if (parsed_args[3].u_int < 1 || parsed_args[3].u_int > 100) {
        mp_raise_ValueError(MP_ERROR_TEXT("quality must be 1 to 100"));
    }
    self->config = (jpeg_enc_config_t)DEFAULT_JPEG_ENC_CONFIG();
    self->config.height = jpeg_get_resolution(parsed_args[0].u_int);
    self->config.width = jpeg_get_resolution(parsed_args[1].u_int);
    if (self->config.height == 0 || self->config.width == 0) {
        mp_raise_ValueError(MP_ERROR_TEXT("width or height out of range"));
    }
    self->config.quality = parsed_args[3].u_int;
    self->config.rotate = jpeg_get_rotation_code(parsed_args[4].u_int);
    if (parsed_args[2].u_obj != mp_const_none) {
        self->config.src_type = jpeg_get_format_code(mp_obj_str_get_str(parsed_args[2].u_obj));
    }

    jpeg_error_t ret = jpeg_enc_open(&self->config, &self->jpeg_enc);
    if (ret != JPEG_ERR_OK) {
        jpeg_err_to_mp_exception(ret, "Failed to initialize JPEG encoder object");
    }

    self->workbuf_size = jpeg_encoder_max_size(self->config.width, self->config.height, self->config.quality);
    self->workbuf = (uint8_t *)malloc(self->workbuf_size);
    if (self->workbuf == NULL) {
        mp_raise_msg(&mp_type_MemoryError, MP_ERROR_TEXT("Failed to allocate work buffer"));
    }

    return MP_OBJ_FROM_PTR(self);
}

// Size of the raw image the encoder reads
static size_t jpeg_encoder_input_size(const jpeg_enc_config_t *config) {
    size_t pixels = (size_t)config->width * config->height;
    switch (config->src_type) {
        case JPEG_PIXEL_FORMAT_GRAY:
            return pixels;
        case JPEG_PIXEL_FORMAT_YCbY2YCrY2:
            return pixels + pixels / 2;
        case JPEG_PIXEL_FORMAT_RGB888:
            return pixels * 3;
        case JPEG_PIXEL_FORMAT_RGBA:
            return pixels * 4;
        default:
            return pixels * 2;
    }
}

static mp_obj_t jpeg_encoder_encode(mp_obj_t self_in, mp_obj_t img_data) {
    jpeg_encoder_obj_t *self = MP_OBJ_TO_PTR(self_in);
    if (self->jpeg_enc == NULL || self->workbuf == NULL) {
        mp_raise_ValueError(MP_ERROR_TEXT("Encoder is closed"));
    }
    mp_buffer_info_t bufinfo;
    mp_get_buffer_raise(img_data, &bufinfo, MP_BUFFER_READ);
    size_t need = jpeg_encoder_input_size(&self->config);
    if (bufinfo.len < need) {
        mp_raise_msg_varg(&mp_type_ValueError, MP_ERROR_TEXT("Image data too small: need %d bytes, got %d"),
            (int)need, (int)bufinfo.len);
    }

    jpeg_error_t ret = JPEG_ERR_OK;
    int out_len = 0;
    // encode the image
    ret = jpeg_enc_process(self->jpeg_enc, bufinfo.buf, bufinfo.len, self->workbuf, self->workbuf_size, &out_len);
    if (ret != JPEG_ERR_OK) {
        jpeg_err_to_mp_exception(ret, "JPEG encoding failed");
    }

    mp_obj_t out_data = mp_obj_new_bytes(self->workbuf, out_len);
    return out_data;
}
static MP_DEFINE_CONST_FUN_OBJ_2(jpeg_encoder_encode_obj, jpeg_encoder_encode);

// `__del__()` method
static mp_obj_t jpeg_encoder_del(mp_obj_t self_in) {
    jpeg_encoder_obj_t *self = MP_OBJ_TO_PTR(self_in);
    if (self->jpeg_enc) {
        jpeg_enc_close(self->jpeg_enc);
        self->jpeg_enc = NULL;
    }
    if (self->workbuf) {
        free(self->workbuf);
        self->workbuf = NULL;
    }
    return mp_const_none;
}
static MP_DEFINE_CONST_FUN_OBJ_1(jpeg_encoder_del_obj, jpeg_encoder_del);

// `__exit__(exc_type, exc_value, traceback)` method
static mp_obj_t jpeg_encoder_exit(size_t n_args, const mp_obj_t *args) {
    return jpeg_encoder_del(args[0]);
}
static MP_DEFINE_CONST_FUN_OBJ_VAR_BETWEEN(jpeg_encoder_exit_obj, 4, 4, jpeg_encoder_exit);

static const mp_rom_map_elem_t jpeg_encoder_locals_dict_table[] = {
    {MP_ROM_QSTR(MP_QSTR_encode), MP_ROM_PTR(&jpeg_encoder_encode_obj)},
    {MP_ROM_QSTR(MP_QSTR___del__), MP_ROM_PTR(&jpeg_encoder_del_obj)},
    {MP_ROM_QSTR(MP_QSTR___enter__), MP_ROM_PTR(&mp_identity_obj)},
    {MP_ROM_QSTR(MP_QSTR___exit__), MP_ROM_PTR(&jpeg_encoder_exit_obj)},
};
static MP_DEFINE_CONST_DICT(jpeg_encoder_locals_dict, jpeg_encoder_locals_dict_table);

MP_DEFINE_CONST_OBJ_TYPE(
    mp_jpeg_encoder_type,
    MP_QSTR_Encoder,
    MP_TYPE_FLAG_NONE,
    make_new, jpeg_encoder_make_new,
    locals_dict, &jpeg_encoder_locals_dict
);

// The macro is misspelled in the driver
#if defined(ESP_JPEG_VERSION)
#define MP_JPEG_DRIVER_VERSION ESP_JPEG_VERSION
#elif defined(ESP_JPEG_VERION)
#define MP_JPEG_DRIVER_VERSION ESP_JPEG_VERION
#else
#define MP_JPEG_DRIVER_VERSION "unknown"
#endif

static mp_obj_t mp_jpeg_driver_version(void) {
    static const char jpeg_version_str[] = MP_JPEG_DRIVER_VERSION;
    return mp_obj_new_str(jpeg_version_str, strlen(jpeg_version_str));
}
static MP_DEFINE_CONST_FUN_OBJ_0(mp_jpeg_driver_version_obj, mp_jpeg_driver_version);

static const mp_rom_map_elem_t jpeg_module_globals_table[] = {
    {MP_ROM_QSTR(MP_QSTR_Decoder), MP_ROM_PTR(&mp_jpeg_decoder_type)},
    {MP_ROM_QSTR(MP_QSTR_Encoder), MP_ROM_PTR(&mp_jpeg_encoder_type)},
    {MP_ROM_QSTR(MP_QSTR_version), MP_ROM_PTR(&mp_jpeg_driver_version_obj)},
};

static MP_DEFINE_CONST_DICT(mp_module_jpeg_globals, jpeg_module_globals_table);

const mp_obj_module_t mp_module_jpeg = {
    .base = {&mp_type_module},
    .globals = (mp_obj_dict_t *)&mp_module_jpeg_globals,
};

MP_REGISTER_MODULE(MP_QSTR_jpeg, mp_module_jpeg);
