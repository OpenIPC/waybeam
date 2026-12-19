# MI struct sizes on Star6E and Maruko

The SigmaStar MI libraries copy a fixed number of bytes to or from the struct a
caller passes in. If our struct is smaller, the library reads or writes past
it on our stack, and nothing reports it. This page lists the sizes the
**shipped libraries** use, which is what the `_Static_assert`s in
`include/star6e.h`, `src/star6e_cus3a.c` and `src/maruko_cus3a.c` hold.

| Call | Library | Bytes copied | Our struct |
|---|---|---|---|
| `MI_VIF_SetDevAttr` | `libs/star6e/libmi_vif.so` | 52 in | `i6_vif_dev` (`MI_VIF_DevAttr_t`) |
| `MI_VENC_SetRcParam` / `GetRcParam` | `libs/star6e/libmi_venc.so` | 56 in / 56 out | `MI_VENC_RcParam_t` |
| `MI_VENC_GetRcParam` | `vendor-libs/maruko/libmi_venc.so` | 56 out | `MI_VENC_RcParam_t` |
| `MI_ISP_CUS3A_GetAeStatus` | `libs/star6e/libmi_isp.so` | 65 out | `Cus3aAeInfo` |
| `MI_ISP_CUS3A_GetAeStatus` | `vendor-libs/maruko/libmi_isp.so` | 87 out | `MarukoAeInfo` |

Before 0.96.26 our structs were 48, 52, 52, 48 and 48 bytes.

## Which header to trust

The shipped `.so` files. The vendor headers do not always match them:

- The Pudding (Star6E) SDK `mi_venc_datatype.h` has an extra `s32VIQPDelta`
  in the CBR and AVBR structs, which makes `MI_VENC_RcParam_t` 60 bytes. The
  Star6E library copies 56, and our CBR layout without that field is the
  one `video0.minQp` / `qpDelta` work against on the device.
- The Maruko SDK `mi_venc_datatype.h` agrees with the library (56).
- `CusAEInfo_t` is 65 bytes in the SDK's `isp/pudding/` variant and 87 in
  its `isp/maruko/` variant (the latter adds the sync-3A fields and
  `stSync3AChMap[8]`).

CV610 is not affected: it builds against the HiSilicon SDK headers, and the
MPI wrappers encode the struct size in the ioctl number, which matches them
(`ot_venc_rc_param` 280, `ot_vi_dev_attr` 120, `ot_venc_chn_attr` 148).

## Star6E VPE structs

Star6E must use `i6e_vpe_chn` and `i6e_vpe_para` for `MI_VPE_ChannelAttr_t`
and `MI_VPE_ChannelParam_t`; Maruko and the other platforms keep the `i6_`
variants (`include/star6e.h`, types in `include/sigmastar_types.h`). The `i6_`
structs are smaller: `i6e_vpe_chn` adds `lensInit` before `lensAdjOn`, and
`i6e_vpe_para` inserts `lensAdj` in the middle, after `reserved[16]`, so every
later field (`hdr`, `level3DNR`, `mirror`, `flip`) moves. With the `i6_`
structs the Star6E driver reads past the end and misreads the shifted fields,
VPE init is corrupted and the VIF->VPE REALTIME link breaks. It shows as no
encoded frames and a dmesg flood of
`_MI_VIF_EnqueueOutputTaskDev[1340]: layout type 2, bindmode 4 not sync err`.
(from the former VIF_VPE_SYNC_ERROR_POSTMORTEM.md)

## How to read a copy size

```sh
LIB=libs/star6e/libmi_venc.so SYM=MI_VENC_GetRcParam
set -- $(arm-linux-gnueabihf-objdump -T $LIB | awk -v S=$SYM '$NF==S{print $1,$5}')
a=$1 s=$2
arm-linux-gnueabihf-objdump -d --no-show-raw-insn \
    --start-address=0x$a --stop-address=$(printf '0x%x' $((0x$a+0x$s))) $LIB
```

- **`MI_VENC_*`, `MI_VIF_*`:** the wrapper `memset`s an ioctl buffer, then
  copies the caller's struct in (or out) with `ldmia`/`stmia` runs. Each
  4-register run is 16 bytes, plus the trailing loads.
- **`MI_ISP_CUS3A_*`:** the wrapper builds a request
  `{header size, data size, API id, channel, ...}` and calls
  `_MI_ISP_GetIspApiData` (Star6E) or `MI_ISP_GENERAL_GetIspApiData`
  (Maruko). The data size is the second word: `movs r3, #65` on Star6E, and
  `0x57` in the literal pool on Maruko.

To get our own size, compile a one-line `sizeof` probe with
`arm-linux-gnueabihf-gcc -S -DPLATFORM_STAR6E -Iinclude` and read the
`.word`. Pointer-carrying structs differ on a 64-bit host, so the
`MI_VENC_RcParam_t` assert only runs where pointers are 4 bytes.
