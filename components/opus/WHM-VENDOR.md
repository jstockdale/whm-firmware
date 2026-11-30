# libopus, vendored: the decoder only (0.76.0-rc4)

This directory is part of **libopus 1.5.2** by the Xiph.Org Foundation
and the Opus contributors (BSD 3-clause, see `COPYING`; the patent
licences, `LICENSE_PLEASE_READ.txt`), from
<https://gitlab.xiph.org/xiph/opus> (mirror
<https://github.com/xiph/opus>), tag `v1.5.2`, commit
`ddbe48383984d56acd9e1ab6a090c54ca6b735a6` (2024-04-10). It decodes the
live lane's sound on every panel (docs/MEDIA.md, "The sound";
`main/mp3_player.c`, MODE L).

## What is here

The 63 C files and 50 headers the decoder needs – `src/opus.c`,
`src/opus_decoder.c`, the CELT and SILK decoders and their tables; the
four public headers in `include/` among the 50 – plus `COPYING`,
`AUTHORS` and `LICENSE_PLEASE_READ.txt`. **Every file is unmodified**: the checksums
below are the upstream tag's, and `sha256sum -c` against them passes
(checked at the vendoring and again for the release). Nothing of the
encoder, the float API, the DNN (DRED, OSCE, LACE/NoLACE), the
repacketizer, the multistream API or the platform intrinsics is here.

Two files are this tree's:
- `CMakeLists.txt` – the ESP-IDF component: the decoder's sources, and
  its configuration (below);
- `whm/custom_support.h` – libopus's own allocation hook (with
  `CUSTOM_SUPPORT` defined, `celt/os_support.h` includes it): on the
  panel every allocation – the decoder's state, ~26 KB for 48 kHz
  stereo, and the pseudo-stack, 120 KB once – goes to PSRAM
  (internal RAM is the SSH handshake's); on a computer, plain `malloc`,
  or (`WHM_OPUS_SCRATCH_HOOK`) the host test's own, to measure it.

## The configuration

| Define | Why |
|---|---|
| `OPUS_BUILD` | the library's own sources |
| `FIXED_POINT` | integer arithmetic: the panel has no fast double, and a decode gives the same samples on the panel and in the host tests, bit for bit |
| `DISABLE_FLOAT_API` | no `opus_decode_float`: nothing here uses it |
| `NONTHREADSAFE_PSEUDOSTACK` | one global scratch (`GLOBAL_STACK_SIZE`, 120,000 B, PSRAM) instead of large arrays on the calling task's stack – one task decodes (the live sound's pump); the host test measures its high water (under 32 KB) |
| `ENABLE_HARDENING` | upstream's default since 1.5: an internal inconsistency stops the decoder (`celt_fatal`, an abort – on the panel a restart) instead of running on with bad state; the door checks every packet's framing before the decoder sees it, and the host test runs 200,000 packets of random bytes that pass the door through this build under AddressSanitizer and UndefinedBehaviorSanitizer |
| `CUSTOM_SUPPORT` | `whm/custom_support.h`, above |
| `PACKAGE_VERSION="1.5.2"` | `opus_get_version_string()` |

Compiled `-O2`, with `-Wno-maybe-uninitialized`: GCC 14 raises that
warning in upstream code, and the firmware's build makes warnings errors;
the sources are left as they are.

## Checks

`tools/audio/run_opus_test.sh` (a release gate) builds these sources with
exactly these definitions on a computer and checks: the panel's framing
check (`main/whm_la_pkt.c`) against libopus's own parser, a million
random packets, every verdict and length the same; real streams from
ffmpeg's libopus (CELT 128, 160 and 64 kbit/s, SILK voice, low delay)
decoded against ffmpeg's own decode (SNR ≥ 60 dB), with packets lost
(concealment); the pseudo-stack's high water; and the fuzz above.

## Updating

Replace the files listed below from a newer tag, keep the two files of
this tree, regenerate the list (`sha256sum` of each, from the tag's
checkout) and run `tools/audio/run_opus_test.sh`. A new file the decoder
needs shows as an undefined symbol at link; add it to `CMakeLists.txt`.

## The files and their upstream SHA-256

    f9fd849e652219ce98e008303370b352d37663d0ffb27b8dc514ad93c9c7438b  AUTHORS
    01e1167d54a096d123cf6dfbbeb19587278845c6481d2d66d545669846079551  COPYING
    7efb4989e0cd1b256229bdf2f09300c5d14e35db0e7476bfb87fac243498273d  LICENSE_PLEASE_READ.txt
    0214dfe2aabb3b81d88fe814b8253fc2ec6da12bbbc98e08c1011a5bd60e3b29  celt/_kiss_fft_guts.h
    f68968ce97da945db33f844374ffc31f9200be229bf9da1b56735eb8e969ee00  celt/arch.h
    4f17c6b37cd2897d0ed879c46fe2ac104bf20deb1d7a07d8099f83dddc2f1cde  celt/bands.c
    66148fa2b890edf76608a45f4ee92743be57078a6f1447528361699a7479c62c  celt/bands.h
    5a6ccbc8e3d8c00ac016374c5bf8f8ef8201105f6a63b322d6ec1f9335dc68f9  celt/celt.c
    310d09b94f97b639c3c9fcc701da0c12479bb0c956592f474d77b22f2f1f2d28  celt/celt.h
    1bce4daa2382b89b32655421a6ec8f95c3bd153ffb9409b954a828c40571316e  celt/celt_decoder.c
    209b855d46bf3e61710ca60168a96c66ada224fa9a5fd8e59ed975860b562aed  celt/celt_lpc.c
    02f9b93d364d80c0a2cf41593b0b249b5dd82eabe543cbf439dfeb5c7ceeb8fe  celt/celt_lpc.h
    02bf67720c974a87fa96aad556c4847acc3370ecd16a95170193724197bc9c0e  celt/cpu_support.h
    2080bc580870ef59b4382400ea79cbf0c4041d93e3e53175b01c1ac981ac4a8b  celt/cwrs.c
    7705be67d58e7fbdea384dde5f3c404ef814fbb8ecbfca61f731d11e8201bdc7  celt/cwrs.h
    c1100f45bdf70d2243740a7891a5def54cf483b51d024a35ac915b630639b556  celt/ecintrin.h
    fb52778fb752126b6da6366d29d532ee98d66eb366a28e913562eb9520ba9208  celt/entcode.c
    08b8432b85d844efe4357a1ab6a3b4573d325d50ea918179b5d38384ee256d0c  celt/entcode.h
    f2d74695ceeb927210dcf76d653241ebdfd465a1c23128604640d218cdd93c38  celt/entdec.c
    31485453c516ad9be38a03b50a3c450fd5a9b7c7fad2d9e6c05357fd07efe0a9  celt/entdec.h
    7a31fd300f15b48757b77176c8067e15563318e56b114596f88a07672331fd7d  celt/entenc.c
    1d94e58c8c007d4012fbdc85c365fb68f9a1a75af100f5f61d259d886434c8a5  celt/entenc.h
    0185be2436b154667da33fc7bd8af6c07290980681c767fb2d3c89985cf7d308  celt/fixed_generic.h
    eb057e62df3e9fb1d4d9bb4a25804e89886037a7c5465bc8f1069570e572b003  celt/float_cast.h
    badf5056eb5eb8ee79d78cd88ffe3b3a39d84ba27e28c90ccda48b503acdb465  celt/kiss_fft.c
    4d527e0570217179632b49f7eb720ffb6bb3068a49c9700f2599e9ad42406dcc  celt/kiss_fft.h
    6a33bdc5bf3a3350f51f92aafa281e4163fdffc88c9e7b0718f6eb770dc595e7  celt/laplace.c
    27102a1e7f24879c6871df971b7215b119d574bc25a3af9740c343d3b285ae82  celt/laplace.h
    ae290fb07e3a10b7a93af524898a5b738e6cb48c5b1e7d24e7fb44fb6249d903  celt/mathops.c
    18969073f5f53798a5e9f37d05fcf6a26ad4cc8c9ffb3e5d88d8bc0523c17960  celt/mathops.h
    03f60fbde8d658d552e26cb2b5b89110eca4f7d1864fe8f3f687c940409b172b  celt/mdct.c
    c70bd44adeaccc26aa70c8678acb4f0ecb6371c2290741ffe87c44ab3f03ab3a  celt/mdct.h
    5974c2341889a1c2e9775c2a21b3a55d4cbc1ebef90fe4412789aca4f4a19504  celt/mfrngcod.h
    aa5c32f1848cf089ea1fef506deda0079d42e191119b99b460abecb8c43df5e6  celt/modes.c
    c38ac61f218a9ff27a0222bb2ebffe9bd8203041fa0a38fe733ece7f1bed0b1a  celt/modes.h
    b22f66390f3e1670a346ddb935eb6a7bb84133a7bb549ac629fef80bebafdf46  celt/os_support.h
    c92f5d1918eb5168481ed7a7107e71530cbaef48635f82d906b2dd7ded02da45  celt/pitch.c
    9104a47681a39cb58051869434af85557fe0d31aab16d73ddb4ca508b6cb5877  celt/pitch.h
    17c2db926b90cc5984a5885a9c4bcd491b85320ddaffb2880094b4470888ad57  celt/quant_bands.c
    fbe7d733d3dcfd7d2fd3436fb50a62c62a327997b479c9c72770900b7e6abfe0  celt/quant_bands.h
    5b440dbfa8fc8c7fab58458f51f5e8e771430793a3270e91fd433b33af5c0ebd  celt/rate.c
    fd7d4e7263e57fe57f6d0e2d9c8bf0e59a98ade0d5af561ebbc2df40328a28a6  celt/rate.h
    70faa3261314c8b8fa74ad226f9d403251ee10b1f37a8fd630141d06853b921d  celt/stack_alloc.h
    fd5405b0b95073d6fa8810395a79a50e9457de20a4eb65e67421c01da01ce7c6  celt/static_modes_fixed.h
    6bcac75293c49b302112546f84d088888e2e413634c6144fa7e0eabc1220c0ab  celt/vq.c
    7ae88b5432a9ddd666ab61c9a608107535a7ecc7126df5a42787147049abc1ae  celt/vq.h
    0d5e90fe5d2651ce616b238a81b33d393949b99ef9528efdbd653c0097abbbd4  include/opus.h
    f80f26efecee7485faaf95735dbac148767af316d70a2c7bd1da666b71c6ce4f  include/opus_custom.h
    8918f65309058be1921e59e9ef9cd4081497ce8a487e55cb45c5547046447d9b  include/opus_defines.h
    19cb301ea1eedbcbdbb5049363de061893bf11c20e505a657b69ce6ffa5b11fa  include/opus_types.h
    09005f6b5df3cff217181ea542cb80ab326d2264d8c64c5244749614d205406d  silk/API.h
    e3741a6e4f23f941c1dc4589a7254d5d21f12ae01002376ec36270992daa8b52  silk/CNG.c
    d8d637375bd1e1525ba20dfb9103781becabd9aef9decd64cc3a5402cbc2e838  silk/Inlines.h
    5cd8edb8558515d477f7c65c4f597d15c68d65b6d90cc303965d317666821c23  silk/LPC_analysis_filter.c
    27e0d8a40024c0d6532705792c7278a3ca280e408da71993efeb485fd8f03ea6  silk/LPC_fit.c
    c2cc22922cd31554eaa8920ac31238a901139b9cb7964621f6f5f49bedd2b720  silk/LPC_inv_pred_gain.c
    d6cf28f491e4521002c2569e6a08a2edf07fa0e3e57b86aab4b9938bb5f06a9a  silk/MacroCount.h
    aefab84ea6848a81b1c48bbcf60935f70751ded68853d5c7d0ebb1249bd75773  silk/MacroDebug.h
    8ebf6a66de6d1993ff3ff04b046ad6e9d5b97cbc4b64001ac224c6302353da83  silk/NLSF2A.c
    3d723c92896df39bf399e7758b119d641261048f5e199935e61cab287cf8b8e1  silk/NLSF_decode.c
    14c69720cd90614d8fdf1a0bb05a051598b00783370633323bafec8ff310e2ac  silk/NLSF_stabilize.c
    e94e9519bb38aa5ed30e4dc75fe4a24942a315c9ec16ae21bba39437cdd85671  silk/NLSF_unpack.c
    e13a472857e530f5a47c2d236e3ac8c222979495c663b468c14d1f513c7ea873  silk/PLC.c
    5b895f276954967fc43beec3a34395eee7c21f0b34e72278f12aeb02429fb3ec  silk/PLC.h
    5ece0b4b125f14e1bc5b24dd6e5b3cf59faff7f375ad084d0c87369fa30ed88c  silk/SigProc_FIX.h
    f01c2e6752d806974054c5b0ac5b9fbe1fef88b59873dcaae87974521f2d0256  silk/bwexpander.c
    8ef8f624ceec0a4abd7eaea8d3d2080dc634517ecddfdba7bda45bf1878eac1e  silk/bwexpander_32.c
    becd3134a77e972d70e2845cf10ac4a597233040c37d58338ffe9085859660a2  silk/code_signs.c
    19de9db5a13970beac7e403caae865779765941d5691624a0c65d414fd32fa0b  silk/control.h
    90ac71f372fb650f3918e0c9b4144a0bd2874d0df0b308426187a5fd236955fd  silk/debug.h
    d9cd0068d9fdb5b85e7790dd203b44ff82e1c66edaf4b13f02768ac9177eeb27  silk/dec_API.c
    36e9a0fe7474ffd295f7a591b9940e36b493b2e8267ed838a3f538ff34fd9c56  silk/decode_core.c
    d76755eb49d7e2ee5106945948c4613d6fbaceeec90d41f5ddc51956e185716d  silk/decode_frame.c
    5056b4bb49cd23c29b52f985f9c0bd069a417ec9bfde5efc498f08b5e20c2efd  silk/decode_indices.c
    d86e43fd07b72472baa5036bacb277600312afc0153d243324b89d8699c8df1b  silk/decode_parameters.c
    b74b8c46973519c2a1ee535ce2f64ac89a93a3c4c0ec2de997d56cc5ca9262fa  silk/decode_pitch.c
    58560300a5a4ae0ee2291349a8667cce5ebb9054c4e5056aeed76e0fe2792f10  silk/decode_pulses.c
    853a596348620d11ede0f2d4390dba8a732c93b4bcb985a39ba17d211ccaf310  silk/decoder_set_fs.c
    78cabc3f77cf94fec0aee9044c5f117b29896a84e9f26815daf6e82f02b726d3  silk/define.h
    3bbf21416af6475200e55cbfeacf8dccef88455e31352735e4d4fecdda84ddd6  silk/errors.h
    070223b7a20976d91c8f557c5552537db2c452e459483d886f78daf71c5d17b7  silk/gain_quant.c
    695355a081ed4de98c67227b241d659236e2e8f51376936ee494864d5af24a10  silk/init_decoder.c
    707db41655415f0849d0c200740ef8b8c2c1e804772424200702d2a5e4370dfc  silk/lin2log.c
    4ce500b6b3ae8f96a6cce5b93391e85459ec88e640cd8430a32ce7337fed8923  silk/log2lin.c
    ea2a68f2cf066934c08454840906b7c10cb5156c0f81e574ed054d7b7b17a346  silk/macros.h
    3d981830c549cf5668c1ff45c58705150a2113307f66913f85d4d971ce5c9eee  silk/main.h
    ed1230792944c3cdbf1762f5e8a612baaf7349d66d57ade4764f5f7a0961dc98  silk/pitch_est_defines.h
    c0cf34e7d5ced41d7117c345edddc4ecefaf80ef2a55950a3a95582da7e3e334  silk/pitch_est_tables.c
    c535d6ed0f133abebae32d68bf9bc33d02842e96613d15db782b745b6f42c045  silk/resampler.c
    b14e6d03394a911d15eb9860922b7ecdd346d07f728f262d22e42f7bfc17ea3c  silk/resampler_private.h
    c16d50bde74b32c184b37c273c80a072963f8357cccbdd974c16ae24fbc11e80  silk/resampler_private_AR2.c
    584c7b2afbcb56ba03016401408d8eecb1393640eee947d0bae78fc141f425be  silk/resampler_private_IIR_FIR.c
    175b7b6863fecff32d9e36e497bbc666e7083ceb35dcca7d40502de58eb4fabd  silk/resampler_private_down_FIR.c
    f06a982b8856e1575371d147ddb9a03033f0569e8d7f969536133e606ef32a36  silk/resampler_private_up2_HQ.c
    ec3ba5c620ee504d0a902290ae54bc8b434754e57e294a501a82757b9c9d6ddd  silk/resampler_rom.c
    68088e0750482fa05be18d571a02b791576376e3cdc48fd2cc127cf333599efc  silk/resampler_rom.h
    b038e84c7d79bcd31bbf524dba64103d17ab66c5006cd2b6ad7ba3289226cd18  silk/resampler_structs.h
    60b5a2786238f669eb48dc9a81c072707a11691be3a73029ceb643a6dee5d7dd  silk/shell_coder.c
    adf6ce2c63bd04e092e43bece82fb52cd6dc281d2b6bbfdd24f95fd54c27fef1  silk/sort.c
    55298e28fe9248ac067273533140ae73220b4f220222974b1e79accedea9a61a  silk/stereo_MS_to_LR.c
    b852fbd96ea37d0387b523e5aec0526e0afe5d64457c5da44e6d6903cca27e8b  silk/stereo_decode_pred.c
    854f929f001a30ccc32eb49abc798eb03bb36f03633c6b60bf2c814b42f4dd34  silk/structs.h
    710b83c924582cebeb38af168383a4aa57a943bd1faf52267f8b883e59cd9d90  silk/sum_sqr_shift.c
    9cae32dfdc4ab45e5f288a4fd74cf8bb5dace19c651ec54b6c064024434d52c2  silk/table_LSF_cos.c
    ec392c03ba77e7a049fab3c504463f2c6710c4d2c4a777897007a7b0a1b9f959  silk/tables.h
    95b4912701d4dfd46f0364603092885818c00604808c9b7f606e40eec34fb3f0  silk/tables_LTP.c
    94e49118901f9f9e4f09c9c088f6eeb8936f200686517d791440c26c523463f5  silk/tables_NLSF_CB_NB_MB.c
    24a56112a6f606fa30d717e9530bc08e611f27d78a39311c3cd02a00c99fe06b  silk/tables_NLSF_CB_WB.c
    c91e247a6580cef800e544238b63e19e65a5c4242f77692bab1c722575d67866  silk/tables_gain.c
    4402cc477476ebe44385af6817dbea0d214fe15b3ca4ee01304a2db14d88c70a  silk/tables_other.c
    f504bbaf35a2f49df9e18eb6e34c82d18f275c37deba9c2a5c4b5e3891b631d1  silk/tables_pitch_lag.c
    2fb238cd37048303f2dfa033b1e4c4d6decc427ba81c8eccacae5e19dc7b77fd  silk/tables_pulses_per_block.c
    b14426bec77050ddc0c70de297a9f60d7289d5a56912d4074f71ec2231f7a441  silk/typedef.h
    f5ae5ff3e9cef998addeee777dcb283cffcaf0f6ee4452108127e9157cdb2458  src/opus.c
    2f5ec53afdd25ba2ed9fab0c1b91d06c6070613d9b3b0059f6163b2061aa048b  src/opus_decoder.c
    0652628496793f166d0695d8548c6c4d45f4f20683ffdd739f8afa9f6fe806f7  src/opus_private.h
