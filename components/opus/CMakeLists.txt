# libopus 1.5.2, the DECODER only, fixed point (WHM-VENDOR.md): the live
# lane's sound (0.76.0-rc4). Upstream sources, unmodified; the allocation
# hook is whm/custom_support.h.
idf_component_register(
    SRCS
        "src/opus.c" "src/opus_decoder.c"
        "celt/bands.c" "celt/celt.c" "celt/celt_decoder.c" "celt/celt_lpc.c"
        "celt/cwrs.c" "celt/entcode.c" "celt/entdec.c" "celt/entenc.c"
        "celt/kiss_fft.c" "celt/laplace.c" "celt/mathops.c" "celt/mdct.c"
        "celt/modes.c" "celt/pitch.c" "celt/quant_bands.c" "celt/rate.c"
        "celt/vq.c"
        "silk/CNG.c" "silk/LPC_analysis_filter.c" "silk/LPC_fit.c"
        "silk/LPC_inv_pred_gain.c" "silk/NLSF2A.c" "silk/NLSF_decode.c"
        "silk/NLSF_stabilize.c" "silk/NLSF_unpack.c" "silk/PLC.c"
        "silk/bwexpander.c" "silk/bwexpander_32.c" "silk/code_signs.c"
        "silk/dec_API.c" "silk/decode_core.c" "silk/decode_frame.c"
        "silk/decode_indices.c" "silk/decode_parameters.c"
        "silk/decode_pitch.c" "silk/decode_pulses.c" "silk/decoder_set_fs.c"
        "silk/gain_quant.c" "silk/init_decoder.c" "silk/lin2log.c"
        "silk/log2lin.c" "silk/pitch_est_tables.c" "silk/resampler.c"
        "silk/resampler_private_AR2.c" "silk/resampler_private_IIR_FIR.c"
        "silk/resampler_private_down_FIR.c"
        "silk/resampler_private_up2_HQ.c" "silk/resampler_rom.c"
        "silk/shell_coder.c" "silk/sort.c" "silk/stereo_MS_to_LR.c"
        "silk/stereo_decode_pred.c" "silk/sum_sqr_shift.c"
        "silk/table_LSF_cos.c" "silk/tables_LTP.c"
        "silk/tables_NLSF_CB_NB_MB.c" "silk/tables_NLSF_CB_WB.c"
        "silk/tables_gain.c" "silk/tables_other.c" "silk/tables_pitch_lag.c"
        "silk/tables_pulses_per_block.c"
    INCLUDE_DIRS "include"
    PRIV_INCLUDE_DIRS "whm" "celt" "silk" "src"
    PRIV_REQUIRES heap)
# the decoder's configuration (WHM-VENDOR.md): fixed point - integer math,
# so a decode on the panel and on a computer (the host tests) give the same
# samples, bit for bit; no float API; the pseudo-stack, in PSRAM; libopus's
# own hardening (an internal inconsistency aborts rather than corrupts)
target_compile_definitions(${COMPONENT_LIB} PRIVATE
    OPUS_BUILD FIXED_POINT DISABLE_FLOAT_API NONTHREADSAFE_PSEUDOSTACK
    ENABLE_HARDENING CUSTOM_SUPPORT PACKAGE_VERSION="1.5.2")
target_compile_options(${COMPONENT_LIB} PRIVATE -O2 -Wno-maybe-uninitialized)
