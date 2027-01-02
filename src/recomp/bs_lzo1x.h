#ifndef BS_LZO1X_H
#define BS_LZO1X_H

#include <stddef.h>
#include <stdint.h>
#include <string.h>

/* Standard LZO 2.02 status codes matching x86_sub_00101cd0 (lzo1x_decompress_safe). */
#define BS_LZO_E_OK                  0
#define BS_LZO_E_ERROR              (-1)
#define BS_LZO_E_INPUT_OVERRUN      (-4)
#define BS_LZO_E_OUTPUT_OVERRUN     (-5)
#define BS_LZO_E_LOOKBEHIND_OVERRUN (-6)
#define BS_LZO_E_EOF_NOT_FOUND      (-7)
#define BS_LZO_E_INPUT_NOT_CONSUMED (-8)

static inline int bs_lzo1x_decompress_safe(const uint8_t* in, size_t in_len,
                                           uint8_t* out, size_t* out_len) {
    const uint8_t* ip = in;
    const uint8_t* const ip_end = in + in_len;
    uint8_t* op = out;
    uint8_t* const op_end = out + *out_len;
    size_t t;

    *out_len = 0u;
    if (in_len < 3u) {
        return BS_LZO_E_INPUT_OVERRUN;
    }

    if (*ip > 17u) {
        t = (size_t)(*ip++) - 17u;
        if (t < 4u) {
            goto match_next;
        }
        if ((size_t)(op_end - op) < t) {
            goto output_overrun;
        }
        if ((size_t)(ip_end - ip) < t + 1u) {
            goto input_overrun;
        }
        memcpy(op, ip, t);
        op += t;
        ip += t;
        goto first_literal_run;
    }

    for (;;) {
        if (ip >= ip_end) {
            goto input_overrun;
        }
        t = (size_t)(*ip++);
        if (t >= 16u) {
            goto match;
        }
        /* Literal run of length (t + 3). */
        if (t == 0u) {
            for (;;) {
                if (ip >= ip_end) {
                    goto input_overrun;
                }
                if (*ip != 0u) {
                    break;
                }
                t += 255u;
                ip++;
                if (t > (size_t)(op_end - op)) {
                    goto output_overrun;
                }
            }
            t += 15u + (size_t)(*ip++);
        }
        if ((size_t)(op_end - op) < t + 3u) {
            goto output_overrun;
        }
        if ((size_t)(ip_end - ip) < t + 4u) {
            goto input_overrun;
        }
        memcpy(op, ip, t + 3u);
        op += t + 3u;
        ip += t + 3u;

    first_literal_run:
        t = (size_t)(*ip++);
        if (t >= 16u) {
            goto match;
        }
        /* M1 match immediately after literal run: len=3, dist in [2049..3072]. */
        {
            if (ip >= ip_end) {
                goto input_overrun;
            }
            size_t dist = 1u + 0x0800u + (t >> 2) + ((size_t)(*ip++) << 2);
            if (dist > (size_t)(op - out)) {
                goto lookbehind_overrun;
            }
            if ((size_t)(op_end - op) < 3u) {
                goto output_overrun;
            }
            const uint8_t* m_pos = op - dist;
            op[0] = m_pos[0];
            op[1] = m_pos[1];
            op[2] = m_pos[2];
            op += 3u;
            goto match_done;
        }

    match:
        for (;;) {
            size_t dist;
            size_t len;
            if (t >= 64u) {
                /* M2 match: len in [3..8], dist in [1..2048]. */
                if (ip >= ip_end) {
                    goto input_overrun;
                }
                dist = 1u + ((t >> 2) & 7u) + ((size_t)(*ip++) << 3);
                len = (t >> 5) + 1u;
                if (dist > (size_t)(op - out)) {
                    goto lookbehind_overrun;
                }
                if ((size_t)(op_end - op) < len) {
                    goto output_overrun;
                }
                goto copy_match;
            } else if (t >= 32u) {
                /* M3 match: len >= 3, dist in [1..16384]. */
                t &= 31u;
                if (t == 0u) {
                    for (;;) {
                        if (ip >= ip_end) {
                            goto input_overrun;
                        }
                        if (*ip != 0u) {
                            break;
                        }
                        t += 255u;
                        ip++;
                        if (t > (size_t)(op_end - op)) {
                            goto output_overrun;
                        }
                    }
                    t += 31u + (size_t)(*ip++);
                }
                if ((size_t)(ip_end - ip) < 2u) {
                    goto input_overrun;
                }
                dist = 1u + ((size_t)ip[0] >> 2) + ((size_t)ip[1] << 6);
                ip += 2u;
                len = t + 2u;
                if (dist > (size_t)(op - out)) {
                    goto lookbehind_overrun;
                }
                if ((size_t)(op_end - op) < len) {
                    goto output_overrun;
                }
                goto copy_match;
            } else if (t >= 16u) {
                /* M4 match: len >= 3, dist in [16385..49151], or EOF (dist_pre == 0). */
                size_t hi_bit = (t & 8u) << 11;
                t &= 7u;
                if (t == 0u) {
                    for (;;) {
                        if (ip >= ip_end) {
                            goto input_overrun;
                        }
                        if (*ip != 0u) {
                            break;
                        }
                        t += 255u;
                        ip++;
                        if (t > (size_t)(op_end - op)) {
                            goto output_overrun;
                        }
                    }
                    t += 7u + (size_t)(*ip++);
                }
                if ((size_t)(ip_end - ip) < 2u) {
                    goto input_overrun;
                }
                dist = hi_bit + ((size_t)ip[0] >> 2) + ((size_t)ip[1] << 6);
                ip += 2u;
                if (dist == 0u) {
                    goto eof_found;
                }
                dist += 0x4000u;
                len = t + 2u;
                if (dist > (size_t)(op - out)) {
                    goto lookbehind_overrun;
                }
                if ((size_t)(op_end - op) < len) {
                    goto output_overrun;
                }
                goto copy_match;
            } else {
                /* M1 match after match_done: len=2, dist in [1..1024]. */
                if (ip >= ip_end) {
                    goto input_overrun;
                }
                dist = 1u + (t >> 2) + ((size_t)(*ip++) << 2);
                if (dist > (size_t)(op - out)) {
                    goto lookbehind_overrun;
                }
                if ((size_t)(op_end - op) < 2u) {
                    goto output_overrun;
                }
                const uint8_t* m_pos = op - dist;
                op[0] = m_pos[0];
                op[1] = m_pos[1];
                op += 2u;
                goto match_done;
            }

        copy_match:
            {
                const uint8_t* m_pos = op - dist;
                if (dist >= len) {
                    memcpy(op, m_pos, len);
                    op += len;
                } else if (dist == 1u) {
                    memset(op, *m_pos, len);
                    op += len;
                } else {
                    for (size_t k = 0u; k < len; k++) {
                        op[k] = m_pos[k];
                    }
                    op += len;
                }
            }

        match_done:
            t = (size_t)(ip[-2] & 3u);
            if (t == 0u) {
                break;
            }

        match_next:
            if ((size_t)(op_end - op) < t) {
                goto output_overrun;
            }
            if ((size_t)(ip_end - ip) < t + 1u) {
                goto input_overrun;
            }
            *op++ = *ip++;
            if (t > 1u) {
                *op++ = *ip++;
                if (t > 2u) {
                    *op++ = *ip++;
                }
            }
            t = (size_t)(*ip++);
        }
    }

eof_found:
    *out_len = (size_t)(op - out);
    return (ip == ip_end) ? BS_LZO_E_OK
         : (ip < ip_end ? BS_LZO_E_INPUT_NOT_CONSUMED : BS_LZO_E_INPUT_OVERRUN);

input_overrun:
    *out_len = (size_t)(op - out);
    return BS_LZO_E_INPUT_OVERRUN;

output_overrun:
    *out_len = (size_t)(op - out);
    return BS_LZO_E_OUTPUT_OVERRUN;

lookbehind_overrun:
    *out_len = (size_t)(op - out);
    return BS_LZO_E_LOOKBEHIND_OVERRUN;
}

#endif /* BS_LZO1X_H */
