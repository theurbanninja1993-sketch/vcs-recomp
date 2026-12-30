# See README.md. Defines the static libraries behind the `ffmpeg` target.
FetchContent_Declare(
    ffmpeg_source
    URL https://github.com/FFmpeg/FFmpeg/archive/refs/tags/n7.1.1.tar.gz
    URL_HASH SHA256=f117507dc501f2a6c11f9241d8d0c3213846cfad91764361af37befd6b6c523d
    DOWNLOAD_EXTRACT_TIMESTAMP TRUE
    SOURCE_SUBDIR none
)
FetchContent_MakeAvailable(ffmpeg_source)

# avutil and swscale each have files of the same name, and private headers too.
function(ps2x_ffmpeg_part NAME)
    list(TRANSFORM ARGN PREPEND "${ffmpeg_source_SOURCE_DIR}/lib${NAME}/")
    list(TRANSFORM ARGN APPEND ".c")
    add_library(ps2x_${NAME} STATIC ${ARGN})
    target_include_directories(ps2x_${NAME} PUBLIC
        "${CMAKE_CURRENT_SOURCE_DIR}/config" "${ffmpeg_source_SOURCE_DIR}")
    target_compile_definitions(ps2x_${NAME} PRIVATE HAVE_AV_CONFIG_H BUILDING_${NAME} PIC
        _ISOC11_SOURCE _FILE_OFFSET_BITS=64 _LARGEFILE_SOURCE _POSIX_C_SOURCE=200112 _XOPEN_SOURCE=600)
    target_compile_options(ps2x_${NAME} PRIVATE -w -O3 -fno-math-errno -fno-signed-zeros -fomit-frame-pointer)
    set_target_properties(ps2x_${NAME} PROPERTIES C_STANDARD 17 POSITION_INDEPENDENT_CODE ON)
endfunction()

ps2x_ffmpeg_part(avutil
    adler32 aes aes_ctr ambient_viewing_environment audio_fifo avsscanf avstring base64 blowfish bprint
    buffer camellia cast5 channel_layout cpu crc csp des detection_bbox dict display dovi_meta
    downmix_info encryption_info error eval executor fifo file file_open film_grain_params fixed_dsp
    float_dsp frame hash hdr_dynamic_metadata hdr_dynamic_vivid_metadata hmac hwcontext hwcontext_stub
    iamf imgutils integer intmath lfg lls log log2_tab lzo mastering_display_metadata mathematics md5 mem
    murmur3 opt parseutils pixdesc pixelutils random_seed rational rc4 reverse ripemd samplefmt sha sha512
    slicethread spherical stereo3d tea threadmessage time timecode timestamp tree twofish tx tx_double
    tx_float tx_int32 utils uuid version video_enc_params video_hint xga_font_data xtea)
ps2x_ffmpeg_part(swscale
    alphablend gamma half2float hscale hscale_fast_bilinear input options output rgb2rgb slice swscale
    swscale_unscaled utils version vscale yuv2rgb)
ps2x_ffmpeg_part(avcodec
    ac3_parser adts_parser allcodecs avcodec avdct avfft bitstream bitstream_filters blockdsp bsf
    codec_desc codec_par d3d11va decode dirac dv_profile encode error_resilience faandct faanidct fdctdsp
    get_buffer h264chroma hpeldsp idctdsp imgconvert jfdctfst jfdctint jni jrevdct lcevcdec mathtables
    me_cmp mediacodec mpeg12 mpeg12data mpeg12dec mpeg12framerate mpeg_er mpegpicture mpegutils mpegvideo
    mpegvideodata mpegvideo_dec mpegvideo_motion mpegvideo_parser options packet parser parsers profiles
    pthread pthread_frame pthread_slice qsv_api raw refstruct rl simple_idct threadprogress to_upper4
    utils version videodsp vlc vorbis_parser xiph)

target_link_libraries(ps2x_swscale PUBLIC ps2x_avutil)
target_link_libraries(ps2x_avcodec PUBLIC ps2x_avutil)
target_link_libraries(ps2x_avutil PUBLIC m)
