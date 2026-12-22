/*
 * ff_avcdec.c - see ff_avcdec.h.
 *
 * Written for FastForward; distributed under the Apache License 2.0,
 * like libavc.
 */

#include <string.h>

#include "ih264_typedefs.h"
#include "iv.h"
#include "ivd.h"
#include "ih264d.h"
#include "ff_avcdec.h"

/*
 * libavc allocates through pf_aligned_alloc with alignments up to 128.
 * Each block is over-allocated by 16 + alignment bytes; just below the
 * returned pointer sit the raw pointer and the raw size. unsigned long
 * holds a pointer on SAS/C (32-bit) and on LP64 hosts alike.
 */
#define FFAVC_HDR 16

static void *ffavc_aligned_alloc(void *pv_mem_ctxt, WORD32 alignment,
                                 WORD32 size)
{
    ffavc_t *ps = (ffavc_t *)pv_mem_ctxt;
    UWORD32 total;
    UWORD8 *raw;
    unsigned long addr;

    if(size <= 0)
        return NULL;
    if(alignment < 8)
        alignment = 8;
    total = (UWORD32)size + (UWORD32)alignment + FFAVC_HDR;
    raw = (UWORD8 *)ps->pf_alloc(ps->pv_ctx, total);
    if(raw == NULL)
        return NULL;
    addr = ((unsigned long)(raw + FFAVC_HDR) + (unsigned long)alignment - 1) &
           ~((unsigned long)alignment - 1);
    ((void **)addr)[-1] = (void *)raw;
    ((UWORD32 *)(addr - sizeof(void *)))[-1] = total;
    return (void *)addr;
}

static void ffavc_aligned_free(void *pv_mem_ctxt, void *pv_buf)
{
    ffavc_t *ps = (ffavc_t *)pv_mem_ctxt;
    unsigned long addr;

    if(pv_buf == NULL)
        return;
    addr = (unsigned long)pv_buf;
    ps->pf_free(ps->pv_ctx, ((void **)addr)[-1],
                ((UWORD32 *)(addr - sizeof(void *)))[-1]);
}

static IV_API_CALL_STATUS_T ffavc_call(ffavc_t *ps, void *ip, void *op)
{
    return ih264d_api_function((iv_obj_t *)ps->pv_codec, ip, op);
}

static WORD32 ffavc_set_params(ffavc_t *ps, IVD_VIDEO_DECODE_MODE_T e_mode)
{
    ih264d_ctl_set_config_ip_t s_ip;
    ih264d_ctl_set_config_op_t s_op;

    memset(&s_ip, 0, sizeof(s_ip));
    memset(&s_op, 0, sizeof(s_op));
    s_ip.s_ivd_ctl_set_config_ip_t.u4_disp_wd = ps->u4_width;
    switch(ps->u4_skip)
    {
        case FFAVC_SKIP_B:
            s_ip.s_ivd_ctl_set_config_ip_t.e_frm_skip_mode = IVD_SKIP_B;
            break;
        case FFAVC_SKIP_PB:
            s_ip.s_ivd_ctl_set_config_ip_t.e_frm_skip_mode = IVD_SKIP_PB;
            break;
        default:
            s_ip.s_ivd_ctl_set_config_ip_t.e_frm_skip_mode = IVD_SKIP_NONE;
            break;
    }
    s_ip.s_ivd_ctl_set_config_ip_t.e_frm_out_mode = IVD_DISPLAY_FRAME_OUT;
    s_ip.s_ivd_ctl_set_config_ip_t.e_vid_dec_mode = e_mode;
    s_ip.s_ivd_ctl_set_config_ip_t.e_cmd = IVD_CMD_VIDEO_CTL;
    s_ip.s_ivd_ctl_set_config_ip_t.e_sub_cmd = IVD_CMD_CTL_SETPARAMS;
    s_ip.s_ivd_ctl_set_config_ip_t.u4_size = sizeof(s_ip);
    s_op.s_ivd_ctl_set_config_op_t.u4_size = sizeof(s_op);
    return (ffavc_call(ps, &s_ip, &s_op) == IV_SUCCESS) ? FFAVC_OK
                                                         : FFAVC_ERROR;
}

ffavc_t *ffavc_create(ffavc_alloc_fn pf_alloc, ffavc_free_fn pf_free,
                      void *pv_ctx)
{
    ffavc_t *ps;
    ih264d_create_ip_t s_cip;
    ih264d_create_op_t s_cop;
    ih264d_ctl_set_num_cores_ip_t s_nip;
    ih264d_ctl_set_num_cores_op_t s_nop;
    iv_obj_t *ps_obj;

    ps = (ffavc_t *)pf_alloc(pv_ctx, sizeof(ffavc_t));
    if(ps == NULL)
        return NULL;
    memset(ps, 0, sizeof(*ps));
    ps->pf_alloc = pf_alloc;
    ps->pf_free = pf_free;
    ps->pv_ctx = pv_ctx;

    memset(&s_cip, 0, sizeof(s_cip));
    memset(&s_cop, 0, sizeof(s_cop));
    s_cip.s_ivd_create_ip_t.e_cmd = IVD_CMD_CREATE;
    s_cip.s_ivd_create_ip_t.u4_share_disp_buf = 0;
    s_cip.s_ivd_create_ip_t.e_output_format = IV_YUV_420P;
    s_cip.s_ivd_create_ip_t.pf_aligned_alloc = ffavc_aligned_alloc;
    s_cip.s_ivd_create_ip_t.pf_aligned_free = ffavc_aligned_free;
    s_cip.s_ivd_create_ip_t.pv_mem_ctxt = ps;
    s_cip.s_ivd_create_ip_t.u4_size = sizeof(s_cip);
    s_cop.s_ivd_create_op_t.u4_size = sizeof(s_cop);
    if(ih264d_api_function(NULL, &s_cip, &s_cop) != IV_SUCCESS)
    {
        pf_free(pv_ctx, ps, sizeof(ffavc_t));
        return NULL;
    }
    ps_obj = (iv_obj_t *)s_cop.s_ivd_create_op_t.pv_handle;
    ps_obj->pv_fxns = (void *)ih264d_api_function;
    ps_obj->u4_size = sizeof(iv_obj_t);
    ps->pv_codec = ps_obj;

    /* One core: libavc then never creates threads (see ithread.c). */
    memset(&s_nip, 0, sizeof(s_nip));
    memset(&s_nop, 0, sizeof(s_nop));
    s_nip.e_cmd = IVD_CMD_VIDEO_CTL;
    s_nip.e_sub_cmd = (IVD_CONTROL_API_COMMAND_TYPE_T)IH264D_CMD_CTL_SET_NUM_CORES;
    s_nip.u4_num_cores = 1;
    s_nip.u4_size = sizeof(s_nip);
    s_nop.u4_size = sizeof(s_nop);
    (void)ffavc_call(ps, &s_nip, &s_nop);

    if(ffavc_set_params(ps, IVD_DECODE_HEADER) != FFAVC_OK)
    {
        ffavc_destroy(ps);
        return NULL;
    }
    return ps;
}

UWORD32 ffavc_frame_size(ffavc_t *ps)
{
    if(ps == NULL || ps->u4_header_done == 0)
        return 0;
    return ps->u4_width * ps->u4_height +
           2 * ((ps->u4_width >> 1) * (ps->u4_height >> 1));
}

WORD32 ffavc_decode(ffavc_t *ps, UWORD8 *data, UWORD32 len, UWORD8 *out,
                    UWORD32 *pu4_consumed, UWORD32 *pu4_got)
{
    ih264d_video_decode_ip_t s_ip;
    ih264d_video_decode_op_t s_op;
    ivd_video_decode_ip_t *ip;
    ivd_video_decode_op_t *op;
    IV_API_CALL_STATUS_T ret;
    UWORD32 ysize;
    UWORD32 csize;

    *pu4_consumed = 0;
    *pu4_got = 0;
    if(ps == NULL)
        return FFAVC_ERROR;

    memset(&s_ip, 0, sizeof(s_ip));
    memset(&s_op, 0, sizeof(s_op));
    ip = &s_ip.s_ivd_video_decode_ip_t;
    op = &s_op.s_ivd_video_decode_op_t;
    ip->e_cmd = IVD_CMD_VIDEO_DECODE;
    ip->u4_ts = ps->u4_ts_in;
    ip->pv_stream_buffer = data;
    ip->u4_num_Bytes = len;
    ip->u4_size = sizeof(s_ip);
    op->u4_size = sizeof(s_op);

    if(ps->u4_header_done == 0)
    {
        ret = ffavc_call(ps, &s_ip, &s_op);
        *pu4_consumed = op->u4_num_bytes_consumed;
        ps->u4_last_error = op->u4_error_code;
        if(ret == IV_SUCCESS && op->u4_pic_wd != 0 && op->u4_pic_ht != 0)
        {
            ps->u4_width = op->u4_pic_wd;
            ps->u4_height = op->u4_pic_ht;
            ps->u4_header_done = 1;
            if(ffavc_set_params(ps, IVD_DECODE_FRAME) != FFAVC_OK)
                return FFAVC_ERROR;
        }
        return (*pu4_consumed > 0) ? FFAVC_OK : FFAVC_ERROR;
    }

    if(out == NULL)
        return FFAVC_ERROR;
    ysize = ps->u4_width * ps->u4_height;
    csize = (ps->u4_width >> 1) * (ps->u4_height >> 1);
    ip->s_out_buffer.u4_num_bufs = 3;
    ip->s_out_buffer.pu1_bufs[0] = out;
    ip->s_out_buffer.pu1_bufs[1] = out + ysize;
    ip->s_out_buffer.pu1_bufs[2] = out + ysize + csize;
    ip->s_out_buffer.u4_min_out_buf_size[0] = ysize;
    ip->s_out_buffer.u4_min_out_buf_size[1] = csize;
    ip->s_out_buffer.u4_min_out_buf_size[2] = csize;

    ret = ffavc_call(ps, &s_ip, &s_op);
    *pu4_consumed = op->u4_num_bytes_consumed;
    *pu4_got = (op->u4_output_present != 0) ? 1 : 0;
    if(*pu4_got)
        ps->u4_ts_out = op->u4_ts;
    ps->u4_last_error = op->u4_error_code;
    if(ps->u4_flushing)
        return FFAVC_OK;
    if(ret != IV_SUCCESS && *pu4_consumed == 0 && *pu4_got == 0)
        return FFAVC_ERROR;
    return FFAVC_OK;
}

static void ffavc_apply_degrade(ffavc_t *ps)
{
    ih264d_ctl_degrade_ip_t s_ip;
    ih264d_ctl_degrade_op_t s_op;

    memset(&s_ip, 0, sizeof(s_ip));
    memset(&s_op, 0, sizeof(s_op));
    s_ip.u4_size = sizeof(s_ip);
    s_op.u4_size = sizeof(s_op);
    s_ip.e_cmd = IVD_CMD_VIDEO_CTL;
    s_ip.e_sub_cmd = (IVD_CONTROL_API_COMMAND_TYPE_T)IH264D_CMD_CTL_DEGRADE;
    s_ip.i4_nondegrade_interval = 0;
    switch(ps->u4_degrade)
    {
        case FFAVC_DEGRADE_NONREF:
            /* non-ref pictures: no deblock (0x2), fastest MC (0x8) */
            s_ip.i4_degrade_pics = 1;
            s_ip.i4_degrade_type = 0x2 | 0x8;
            break;
        case FFAVC_DEGRADE_ALL:
            /* every picture: no deblock; MC degrade applies to non-ref only */
            s_ip.i4_degrade_pics = 4;
            s_ip.i4_degrade_type = 0x2 | 0x8;
            break;
        default:
            s_ip.i4_degrade_pics = 0;
            s_ip.i4_degrade_type = 0;
            break;
    }
    (void)ffavc_call(ps, &s_ip, &s_op);
}

void ffavc_set_degrade(ffavc_t *ps, UWORD32 u4_mode)
{
    if(ps == NULL || ps->u4_degrade == u4_mode)
        return;
    ps->u4_degrade = u4_mode;
    ffavc_apply_degrade(ps);
}

void ffavc_set_skip(ffavc_t *ps, UWORD32 u4_mode)
{
    if(ps == NULL || ps->u4_skip == u4_mode)
        return;
    ps->u4_skip = u4_mode;
    if(ps->u4_header_done)
        (void)ffavc_set_params(ps, IVD_DECODE_FRAME);
}

void ffavc_flush(ffavc_t *ps)
{
    ivd_ctl_flush_ip_t s_ip;
    ivd_ctl_flush_op_t s_op;

    if(ps == NULL || ps->u4_header_done == 0)
        return;
    memset(&s_ip, 0, sizeof(s_ip));
    memset(&s_op, 0, sizeof(s_op));
    s_ip.e_cmd = IVD_CMD_VIDEO_CTL;
    s_ip.e_sub_cmd = IVD_CMD_CTL_FLUSH;
    s_ip.u4_size = sizeof(s_ip);
    s_op.u4_size = sizeof(s_op);
    (void)ffavc_call(ps, &s_ip, &s_op);
    ps->u4_flushing = 1;
}

void ffavc_reset(ffavc_t *ps)
{
    ivd_ctl_reset_ip_t s_ip;
    ivd_ctl_reset_op_t s_op;

    if(ps == NULL)
        return;
    memset(&s_ip, 0, sizeof(s_ip));
    memset(&s_op, 0, sizeof(s_op));
    s_ip.e_cmd = IVD_CMD_VIDEO_CTL;
    s_ip.e_sub_cmd = IVD_CMD_CTL_RESET;
    s_ip.u4_size = sizeof(s_ip);
    s_op.u4_size = sizeof(s_op);
    (void)ffavc_call(ps, &s_ip, &s_op);
    ps->u4_flushing = 0;
    /* Reset forgets SPS/PPS: parse headers again before frames. */
    ps->u4_header_done = 0;
    (void)ffavc_set_params(ps, IVD_DECODE_HEADER);
    if(ps->u4_degrade != FFAVC_DEGRADE_NONE)
        ffavc_apply_degrade(ps);
}

void ffavc_destroy(ffavc_t *ps)
{
    ivd_delete_ip_t s_ip;
    ivd_delete_op_t s_op;

    if(ps == NULL)
        return;
    if(ps->pv_codec != NULL)
    {
        memset(&s_ip, 0, sizeof(s_ip));
        memset(&s_op, 0, sizeof(s_op));
        s_ip.e_cmd = IVD_CMD_DELETE;
        s_ip.u4_size = sizeof(s_ip);
        s_op.u4_size = sizeof(s_op);
        (void)ffavc_call(ps, &s_ip, &s_op);
    }
    ps->pf_free(ps->pv_ctx, ps, sizeof(ffavc_t));
}
