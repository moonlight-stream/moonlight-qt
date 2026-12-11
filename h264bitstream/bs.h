/*
 * h264bitstream - a library for reading and writing H.264 video
 * Copyright (C) 2005-2007 Auroras Entertainment, LLC
 * Copyright (C) 2008-2011 Avail-TVN
 *
 * Written by Alex Izvorski <aizvorski@gmail.com> and Alex Giladi <alex.giladi@gmail.com>
 *
 * This library is free software; you can redistribute it and/or
 * modify it under the terms of the GNU Lesser General Public
 * License as published by the Free Software Foundation; either
 * version 2.1 of the License, or (at your option) any later version.
 *
 * This library is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the GNU
 * Lesser General Public License for more details.
 *
 * You should have received a copy of the GNU Lesser General Public
 * License along with this library; if not, write to the Free Software
 * Foundation, Inc., 51 Franklin St, Fifth Floor, Boston, MA  02110-1301  USA
 */

#ifndef _H264_BS_H
#define _H264_BS_H        1

#include <stdint.h>
#include <stdlib.h>
#include <string.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef struct
{
	uint8_t* start;
	uint8_t* p;
	uint8_t* end;
	int bits_left;
	int overrun;
} bs_t;

#define _OPTIMIZE_BS_ 1

#if ( _OPTIMIZE_BS_ > 0 )
#ifndef FAST_U8
#define FAST_U8
#endif
#endif

static bs_t* bs_new(uint8_t* buf, size_t size);
static void bs_free(bs_t* b);
static bs_t*  bs_init(bs_t* b, uint8_t* buf, size_t size);
static uint32_t bs_byte_aligned(bs_t* b);
static int bs_eof(bs_t* b);
static int bs_overrun(bs_t* b);
static int bs_pos(bs_t* b);

static uint32_t bs_read_u1(bs_t* b);
static void bs_skip_u1(bs_t* b);
static uint32_t bs_read_u(bs_t* b, int n);
static void bs_skip_u(bs_t* b, int n);
static uint32_t bs_read_u8(bs_t* b);
static uint32_t bs_read_ue(bs_t* b);
static uint32_t bs_read_ue_max(bs_t* b, uint32_t max_val);
static int32_t  bs_read_se(bs_t* b);
static int32_t  bs_read_se_range(bs_t* b, int32_t min_val, int32_t max_val);

static void bs_write_u1(bs_t* b, uint32_t v);
static void bs_write_u(bs_t* b, int n, uint32_t v);
static void bs_write_u8(bs_t* b, uint32_t v);
static void bs_write_ue(bs_t* b, uint32_t v);
static void bs_write_se(bs_t* b, int32_t v);

// IMPLEMENTATION

static inline bs_t* bs_init(bs_t* b, uint8_t* buf, size_t size)
{
    b->start = buf;
    b->p = buf;
    b->end = buf + size;
    b->bits_left = 8;
    b->overrun = 0;
    return b;
}

static inline bs_t* bs_new(uint8_t* buf, size_t size)
{
    bs_t* b = (bs_t*)malloc(sizeof(bs_t));
    if (b == NULL)
    {
        return NULL;
    }
    bs_init(b, buf, size);
    return b;
}

static inline void bs_free(bs_t* b)
{
    free(b);
}

static inline uint32_t bs_byte_aligned(bs_t* b)
{
    return (b->bits_left == 8 || b->overrun);
}

static inline int bs_eof(bs_t* b) { if (b->p >= b->end) { return 1; } else { return 0; } }

static inline int bs_overrun(bs_t* b) { return (b->overrun || b->p > b->end) ? 1 : 0; }

static inline int bs_pos(bs_t* b) { if (b->p > b->end) { return (int)(b->end - b->start); } else { return (int)(b->p - b->start); } }

static inline uint32_t bs_read_u1(bs_t* b)
{
    uint32_t r = 0;

    if (b->overrun || bs_eof(b))
    {
        b->overrun = 1;
        return 0;
    }

    b->bits_left--;
    r = ((*(b->p)) >> b->bits_left) & 0x01;

    if (b->bits_left == 0) { b->p ++; b->bits_left = 8; }

    return r;
}

static inline void bs_skip_u1(bs_t* b)
{
    if (b->overrun || bs_eof(b))
    {
        b->overrun = 1;
        return;
    }

    b->bits_left--;
    if (b->bits_left == 0) { b->p ++; b->bits_left = 8; }
}

static inline uint32_t bs_read_u(bs_t* b, int n)
{
    uint32_t r = 0;
    int i;
    if (b->overrun || n < 0 || n > 32)
    {
        b->overrun = 1;
        return 0;
    }
    for (i = 0; i < n && !b->overrun; i++)
    {
        r |= ( bs_read_u1(b) << ( n - i - 1 ) );
    }
    return b->overrun ? 0 : r;
}

static inline void bs_skip_u(bs_t* b, int n)
{
    int i;
    if (b->overrun || n < 0)
    {
        b->overrun = 1;
        return;
    }
    for ( i = 0; i < n && !b->overrun; i++ )
    {
        bs_skip_u1( b );
    }
}

static inline uint32_t bs_read_u8(bs_t* b)
{
#ifdef FAST_U8
    if (b->bits_left == 8) // can do fast read
    {
        if (b->overrun || bs_eof(b))
        {
            b->overrun = 1;
            return 0;
        }
        uint32_t r = b->p[0];
        b->p++;
        return r;
    }
#endif
    return bs_read_u(b, 8);
}

static inline uint32_t bs_read_ue(bs_t* b)
{
    uint32_t r = 0;
    int i = 0;

    while (i < 32 && !b->overrun && (bs_read_u1(b) == 0))
    {
        i++;
    }
    if (b->overrun || i >= 32)
    {
        b->overrun = 1;
        return 0;
    }
    r = bs_read_u(b, i);
    if (b->overrun)
    {
        return 0;
    }
    r += (1U << i) - 1U;
    return r;
}

static inline uint32_t bs_read_ue_max(bs_t* b, uint32_t max_val)
{
    uint32_t r = bs_read_ue(b);
    if (b->overrun || r > max_val)
    {
        b->overrun = 1;
        return 0;
    }
    return r;
}

static inline int32_t bs_read_se(bs_t* b)
{
    // Do the math in unsigned space. bs_read_ue() can return values above
    // INT32_MAX, and (r+1)/2 on a signed INT32_MAX is undefined behavior.
    // bs_read_ue() returns at most 0xFFFFFFFE, so both results fit in int32_t.
    uint32_t r = bs_read_ue(b);
    if (r & 0x01)
    {
        return (int32_t)((r >> 1) + 1);
    }
    else
    {
        return -(int32_t)(r >> 1);
    }
}

static inline int32_t bs_read_se_range(bs_t* b, int32_t min_val, int32_t max_val)
{
    int32_t r = bs_read_se(b);
    if (b->overrun || r < min_val || r > max_val)
    {
        b->overrun = 1;
        return 0;
    }
    return r;
}

static inline void bs_write_u1(bs_t* b, uint32_t v)
{
    if (b->overrun || bs_eof(b))
    {
        b->overrun = 1;
        return;
    }

    b->bits_left--;
    (*(b->p)) &= ~(0x01 << b->bits_left);
    (*(b->p)) |= ((v & 0x01) << b->bits_left);

    if (b->bits_left == 0) { b->p ++; b->bits_left = 8; }
}

static inline void bs_write_u(bs_t* b, int n, uint32_t v)
{
    int i;
    if (b->overrun || n < 0 || n > 63)
    {
        b->overrun = 1;
        return;
    }
    for (i = 0; i < n && !b->overrun; i++)
    {
        bs_write_u1(b, (n - i - 1 >= 32) ? 0 : ((v >> ( n - i - 1 ))&0x01) );
    }
}

static inline void bs_write_u8(bs_t* b, uint32_t v)
{
#ifdef FAST_U8
    if (b->bits_left == 8) // can do fast write
    {
        if (b->overrun || bs_eof(b))
        {
            b->overrun = 1;
            return;
        }
        b->p[0] = (uint8_t)v;
        b->p++;
        return;
    }
#endif
    bs_write_u(b, 8, v);
}

static inline void bs_write_ue(bs_t* b, uint32_t v)
{
    static const int len_table[256] =
    {
        1,
        1,
        2,2,
        3,3,3,3,
        4,4,4,4,4,4,4,4,
        5,5,5,5,5,5,5,5,5,5,5,5,5,5,5,5,
        6,6,6,6,6,6,6,6,6,6,6,6,6,6,6,6,
        6,6,6,6,6,6,6,6,6,6,6,6,6,6,6,6,
        7,7,7,7,7,7,7,7,7,7,7,7,7,7,7,7,
        7,7,7,7,7,7,7,7,7,7,7,7,7,7,7,7,
        7,7,7,7,7,7,7,7,7,7,7,7,7,7,7,7,
        7,7,7,7,7,7,7,7,7,7,7,7,7,7,7,7,
        8,8,8,8,8,8,8,8,8,8,8,8,8,8,8,8,
        8,8,8,8,8,8,8,8,8,8,8,8,8,8,8,8,
        8,8,8,8,8,8,8,8,8,8,8,8,8,8,8,8,
        8,8,8,8,8,8,8,8,8,8,8,8,8,8,8,8,
        8,8,8,8,8,8,8,8,8,8,8,8,8,8,8,8,
        8,8,8,8,8,8,8,8,8,8,8,8,8,8,8,8,
        8,8,8,8,8,8,8,8,8,8,8,8,8,8,8,8,
        8,8,8,8,8,8,8,8,8,8,8,8,8,8,8,8,
    };

    int len;

    if (b->overrun || v == 0xFFFFFFFF)
    {
        b->overrun = 1;
        return;
    }

    if (v == 0)
    {
        bs_write_u1(b, 1);
    }
    else
    {
        v++;

        if (v >= 0x01000000)
        {
            len = 24 + len_table[ v >> 24 ];
        }
        else if(v >= 0x00010000)
        {
            len = 16 + len_table[ v >> 16 ];
        }
        else if(v >= 0x00000100)
        {
            len =  8 + len_table[ v >>  8 ];
        }
        else
        {
            len = len_table[ v ];
        }

        bs_write_u(b, 2*len-1, v);
    }
}

static inline void bs_write_se(bs_t* b, int32_t v)
{
    if (b->overrun || v == INT32_MIN)
    {
        b->overrun = 1;
        return;
    }
    if (v <= 0)
    {
        bs_write_ue(b, (~(uint32_t)v + 1) * 2);
    }
    else
    {
        bs_write_ue(b, ((uint32_t)v) * 2 - 1);
    }
}

#ifdef __cplusplus
}
#endif

#endif
