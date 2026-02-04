/*
   LZ4 - Fast LZ compression algorithm
   Copyright (C) 2011-2015, Yann Collet.

   BSD 2-Clause License (http://www.opensource.org/licenses/bsd-license.php)

   Redistribution and use in source and binary forms, with or without
   modification, are permitted provided that the following conditions are
   met:

       * Redistributions of source code must retain the above copyright
   notice, this list of conditions and the following disclaimer.
       * Redistributions in binary form must reproduce the above
   copyright notice, this list of conditions and the following disclaimer
   in the documentation and/or other materials provided with the
   distribution.

   THIS SOFTWARE IS PROVIDED BY THE COPYRIGHT HOLDERS AND CONTRIBUTORS
   "AS IS" AND ANY EXPRESS OR IMPLIED WARRANTIES, INCLUDING, BUT NOT
   LIMITED TO, THE IMPLIED WARRANTIES OF MERCHANTABILITY AND FITNESS FOR
   A PARTICULAR PURPOSE ARE DISCLAIMED. IN NO EVENT SHALL THE COPYRIGHT
   OWNER OR CONTRIBUTORS BE LIABLE FOR ANY DIRECT, INDIRECT, INCIDENTAL,
   SPECIAL, EXEMPLARY, OR CONSEQUENTIAL DAMAGES (INCLUDING, BUT NOT
   LIMITED TO, PROCUREMENT OF SUBSTITUTE GOODS OR SERVICES; LOSS OF USE,
   DATA, OR PROFITS; OR BUSINESS INTERRUPTION) HOWEVER CAUSED AND ON ANY
   THEORY OF LIABILITY, WHETHER IN CONTRACT, STRICT LIABILITY, OR TORT
   (INCLUDING NEGLIGENCE OR OTHERWISE) ARISING IN ANY WAY OUT OF THE USE
   OF THIS SOFTWARE, EVEN IF ADVISED OF THE POSSIBILITY OF SUCH DAMAGE.

   You can contact the author at :
   - LZ4 source repository : https://github.com/Cyan4973/lz4
   - LZ4 public forum : https://groups.google.com/forum/#!forum/lz4c
*/

/*
 * lz4compress.c
 * 
 * This file is a part of the LZ4 compression module for NSIS.
 * 
 * Copyright (C) 2016-2017 Jason Ross (JasonFriday13)
 * 
 * Licensed under the zlib/libpng license (the "License");
 * you may not use this file except in compliance with the License.
 * 
 * Licence details can be found in the file COPYING.
 * 
 * This software is provided 'as-is', without any express or implied
 * warranty.
 */

/**************************************
*  Tuning parameters
**************************************/
/*
 * HEAPMODE :
 * Select how default compression functions will allocate memory for their hash table,
 * in memory stack (0:default, fastest), or in memory heap (1:requires malloc()).
 */
#define HEAPMODE 0

/*
 * ACCELERATION_DEFAULT :
 * Select "acceleration" for LZ4_compress_fast() when parameter value <= 0
 */
#define ACCELERATION_DEFAULT 1


/**************************************
*  Includes
**************************************/
#include "lz4compress.h"
#include "lz4hccompress.h"


/**************************************
*  Memory routines
**************************************/
#include "lz4common.h"


/**************************************
*  Compiler Options
**************************************/
#ifdef _MSC_VER    /* Visual Studio */
#  define FORCE_INLINE static __forceinline
#  include <intrin.h>
#  pragma warning(disable : 4127)        /* disable: C4127: conditional expression is constant */
#  pragma warning(disable : 4293)        /* disable: C4293: too large shift (32-bits) */
#else
#  if defined(__STDC_VERSION__) && (__STDC_VERSION__ >= 199901L)   /* C99 */
#    if defined(__GNUC__) || defined(__clang__)
#      define FORCE_INLINE static inline __attribute__((always_inline))
#    else
#      define FORCE_INLINE static inline
#    endif
#  else
#    define FORCE_INLINE static
#  endif   /* __STDC_VERSION__ */
#endif  /* _MSC_VER */


#define MAXD_LOG 16
#define MAXD ((1 << MAXD_LOG) - 1)


#ifndef LZ4_COMMONDEFS_ONLY
/**************************************
*  Local Utils
**************************************/
int LZ4_sizeofState() { return LZ4_STREAMSIZE; }


/********************************
*  Compression functions
********************************/

static U32 LZ4_hashSequence(U32 sequence, tableType_t const tableType)
{
    if (tableType == byU16)
        return (((sequence) * 2654435761U) >> ((MINMATCH*8)-(LZ4_HASHLOG+1)));
    else
        return (((sequence) * 2654435761U) >> ((MINMATCH*8)-LZ4_HASHLOG));
}

static const U64 prime5bytes = 889523592379ULL;
static U32 LZ4_hashSequence64(size_t sequence, tableType_t const tableType)
{
    const U32 hashLog = (tableType == byU16) ? LZ4_HASHLOG+1 : LZ4_HASHLOG;
    const U32 hashMask = (1<<hashLog) - 1;
    return ((sequence * prime5bytes) >> (40 - hashLog)) & hashMask;
}

static U32 LZ4_hashSequenceT(size_t sequence, tableType_t const tableType)
{
    if (LZ4_64bits())
        return LZ4_hashSequence64(sequence, tableType);
    return LZ4_hashSequence((U32)sequence, tableType);
}

static U32 LZ4_hashPosition(const void* p, tableType_t tableType) { return LZ4_hashSequenceT(LZ4_read_ARCH(p), tableType); }

static void LZ4_putPositionOnHash(const BYTE* p, U32 h, void* tableBase, tableType_t const tableType, const BYTE* srcBase)
{
    switch (tableType)
    {
    case byPtr: { const BYTE** hashTable = (const BYTE**)tableBase; hashTable[h] = p; return; }
    case byU32: { U32* hashTable = (U32*) tableBase; hashTable[h] = (U32)(p-srcBase); return; }
    case byU16: { U16* hashTable = (U16*) tableBase; hashTable[h] = (U16)(p-srcBase); return; }
    }
}

static void LZ4_putPosition(const BYTE* p, void* tableBase, tableType_t tableType, const BYTE* srcBase)
{
    U32 h = LZ4_hashPosition(p, tableType);
    LZ4_putPositionOnHash(p, h, tableBase, tableType, srcBase);
}

static const BYTE* LZ4_getPositionOnHash(U32 h, void* tableBase, tableType_t tableType, const BYTE* srcBase)
{
    if (tableType == byPtr) { const BYTE** hashTable = (const BYTE**) tableBase; return hashTable[h]; }
    if (tableType == byU32) { U32* hashTable = (U32*) tableBase; return hashTable[h] + srcBase; }
    { U16* hashTable = (U16*) tableBase; return hashTable[h] + srcBase; }   /* default, to ensure a return */
}

static const BYTE* LZ4_getPosition(const BYTE* p, void* tableBase, tableType_t tableType, const BYTE* srcBase)
{
    U32 h = LZ4_hashPosition(p, tableType);
    return LZ4_getPositionOnHash(h, tableBase, tableType, srcBase);
}

FORCE_INLINE int LZ4_compress_generic(
                 void* const ctx,
                 const char* const source,
                 char* const dest,
                 const int inputSize,
                 const int maxOutputSize,
                 const limitedOutput_directive outputLimited,
                 const tableType_t tableType,
                 const dict_directive dict,
                 const dictIssue_directive dictIssue,
                 const U32 acceleration)
{
    LZ4_stream_t_internal* const dictPtr = (LZ4_stream_t_internal*)ctx;

    const BYTE* ip = (const BYTE*) source;
    const BYTE* base;
    const BYTE* lowLimit;
    const BYTE* const lowRefLimit = ip - dictPtr->dictSize;
    const BYTE* const dictionary = dictPtr->dictionary;
    const BYTE* const dictEnd = dictionary + dictPtr->dictSize;
    const size_t dictDelta = dictEnd - (const BYTE*)source;
    const BYTE* anchor = (const BYTE*) source;
    const BYTE* const iend = ip + inputSize;
    const BYTE* const mflimit = iend - MFLIMIT;
    const BYTE* const matchlimit = iend - LASTLITERALS;

    BYTE* op = (BYTE*) dest;
    BYTE* const olimit = op + maxOutputSize;

    U32 forwardH;
    size_t refDelta=0;

    /* Init conditions */
    if ((U32)inputSize > (U32)LZ4_MAX_INPUT_SIZE) return 0;   /* Unsupported input size, too large (or negative) */
    switch(dict)
    {
    case noDict:
    default:
        base = (const BYTE*)source;
        lowLimit = (const BYTE*)source;
        break;
    case withPrefix64k:
        base = (const BYTE*)source - dictPtr->currentOffset;
        lowLimit = (const BYTE*)source - dictPtr->dictSize;
        break;
    case usingExtDict:
        base = (const BYTE*)source - dictPtr->currentOffset;
        lowLimit = (const BYTE*)source;
        break;
    }
    if ((tableType == byU16) && (inputSize>=LZ4_64Klimit)) return 0;   /* Size too large (not within 64K limit) */
    if (inputSize<LZ4_minLength) goto _last_literals;                  /* Input too small, no compression (all literals) */

    /* First Byte */
    LZ4_putPosition(ip, ctx, tableType, base);
    ip++; forwardH = LZ4_hashPosition(ip, tableType);

    /* Main Loop */
    for ( ; ; )
    {
        const BYTE* match;
        BYTE* token;
        {
            const BYTE* forwardIp = ip;
            unsigned step = 1;
            unsigned searchMatchNb = acceleration << LZ4_skipTrigger;

            /* Find a match */
            do {
                U32 h = forwardH;
                ip = forwardIp;
                forwardIp += step;
                step = (searchMatchNb++ >> LZ4_skipTrigger);

                if (unlikely(forwardIp > mflimit)) goto _last_literals;

                match = LZ4_getPositionOnHash(h, ctx, tableType, base);
                if (dict==usingExtDict)
                {
                    if (match<(const BYTE*)source)
                    {
                        refDelta = dictDelta;
                        lowLimit = dictionary;
                    }
                    else
                    {
                        refDelta = 0;
                        lowLimit = (const BYTE*)source;
                    }
                }
                forwardH = LZ4_hashPosition(forwardIp, tableType);
                LZ4_putPositionOnHash(ip, h, ctx, tableType, base);

            } while ( ((dictIssue==dictSmall) ? (match < lowRefLimit) : 0)
                || ((tableType==byU16) ? 0 : (match + MAXD < ip))
                || (LZ4_read32(match+refDelta) != LZ4_read32(ip)) );
        }

        /* Catch up */
        while ((ip>anchor) && (match+refDelta > lowLimit) && (unlikely(ip[-1]==match[refDelta-1]))) { ip--; match--; }

        {
            /* Encode Literal length */
            unsigned litLength = (unsigned)(ip - anchor);
            token = op++;
            if ((outputLimited) && (unlikely(op + litLength + (2 + 1 + LASTLITERALS) + (litLength/255) > olimit)))
                return 0;   /* Check output limit */
            if (litLength>=RUN_MASK)
            {
                int len = (int)litLength-RUN_MASK;
                *token=(RUN_MASK<<ML_BITS);
                for(; len >= 255 ; len-=255) *op++ = 255;
                *op++ = (BYTE)len;
            }
            else *token = (BYTE)(litLength<<ML_BITS);

            /* Copy Literals */
            LZ4_wildCopy(op, anchor, op+litLength);
            op+=litLength;
        }

_next_match:
        /* Encode Offset */
        LZ4_writeLE16(op, (U16)(ip-match)); op+=2;

        /* Encode MatchLength */
        {
            unsigned matchLength;

            if ((dict==usingExtDict) && (lowLimit==dictionary))
            {
                const BYTE* limit;
                match += refDelta;
                limit = ip + (dictEnd-match);
                if (limit > matchlimit) limit = matchlimit;
                matchLength = LZ4_count(ip+MINMATCH, match+MINMATCH, limit);
                ip += MINMATCH + matchLength;
                if (ip==limit)
                {
                    unsigned more = LZ4_count(ip, (const BYTE*)source, matchlimit);
                    matchLength += more;
                    ip += more;
                }
            }
            else
            {
                matchLength = LZ4_count(ip+MINMATCH, match+MINMATCH, matchlimit);
                ip += MINMATCH + matchLength;
            }

            if ((outputLimited) && (unlikely(op + (1 + LASTLITERALS) + (matchLength>>8) > olimit)))
                return 0;    /* Check output limit */
            if (matchLength>=ML_MASK)
            {
                *token += ML_MASK;
                matchLength -= ML_MASK;
                for (; matchLength >= 510 ; matchLength-=510) { *op++ = 255; *op++ = 255; }
                if (matchLength >= 255) { matchLength-=255; *op++ = 255; }
                *op++ = (BYTE)matchLength;
            }
            else *token += (BYTE)(matchLength);
        }

        anchor = ip;

        /* Test end of chunk */
        if (ip > mflimit) break;

        /* Fill table */
        LZ4_putPosition(ip-2, ctx, tableType, base);

        /* Test next position */
        match = LZ4_getPosition(ip, ctx, tableType, base);
        if (dict==usingExtDict)
        {
            if (match<(const BYTE*)source)
            {
                refDelta = dictDelta;
                lowLimit = dictionary;
            }
            else
            {
                refDelta = 0;
                lowLimit = (const BYTE*)source;
            }
        }
        LZ4_putPosition(ip, ctx, tableType, base);
        if ( ((dictIssue==dictSmall) ? (match>=lowRefLimit) : 1)
            && (match+MAXD>=ip)
            && (LZ4_read32(match+refDelta)==LZ4_read32(ip)) )
        { token=op++; *token=0; goto _next_match; }

        /* Prepare next loop */
        forwardH = LZ4_hashPosition(++ip, tableType);
    }

_last_literals:
    /* Encode Last Literals */
    {
        const size_t lastRun = (size_t)(iend - anchor);
        if ((outputLimited) && ((op - (BYTE*)dest) + lastRun + 1 + ((lastRun+255-RUN_MASK)/255) > (U32)maxOutputSize))
            return 0;   /* Check output limit */
        if (lastRun >= RUN_MASK)
        {
            size_t accumulator = lastRun - RUN_MASK;
            *op++ = RUN_MASK << ML_BITS;
            for(; accumulator >= 255 ; accumulator-=255) *op++ = 255;
            *op++ = (BYTE) accumulator;
        }
        else
        {
            *op++ = (BYTE)(lastRun<<ML_BITS);
        }
        MEM_CPY(op, anchor, lastRun);
        op += lastRun;
    }

    /* End */
    return (int) (((char*)op)-dest);
}


int LZ4_compress_fast_extState(void* state, const char* source, char* dest, int inputSize, int maxOutputSize, int acceleration)
{
    LZ4_resetStream((LZ4_stream_t*)state);
    if (acceleration < 1) acceleration = ACCELERATION_DEFAULT;

    if (maxOutputSize >= LZ4_compressBound(inputSize))
    {
        if (inputSize < LZ4_64Klimit)
            return LZ4_compress_generic(state, source, dest, inputSize, 0, notLimited, byU16,                        noDict, noDictIssue, acceleration);
        else
            return LZ4_compress_generic(state, source, dest, inputSize, 0, notLimited, LZ4_64bits() ? byU32 : byPtr, noDict, noDictIssue, acceleration);
    }
    else
    {
        if (inputSize < LZ4_64Klimit)
            return LZ4_compress_generic(state, source, dest, inputSize, maxOutputSize, limitedOutput, byU16,                        noDict, noDictIssue, acceleration);
        else
            return LZ4_compress_generic(state, source, dest, inputSize, maxOutputSize, limitedOutput, LZ4_64bits() ? byU32 : byPtr, noDict, noDictIssue, acceleration);
    }
}


int LZ4_compress_fast(const char* source, char* dest, int inputSize, int maxOutputSize, int acceleration)
{
#if (HEAPMODE)
    void* ctxPtr = ALLOCATOR(1, sizeof(LZ4_stream_t));   /* malloc-calloc always properly aligned */
#else
    LZ4_stream_t ctx;
    void* ctxPtr = &ctx;
#endif

    int result = LZ4_compress_fast_extState(ctxPtr, source, dest, inputSize, maxOutputSize, acceleration);

#if (HEAPMODE)
    FREEMEM(ctxPtr);
#endif
    return result;
}


int LZ4_compress_default(const char* source, char* dest, int inputSize, int maxOutputSize)
{
    return LZ4_compress_fast(source, dest, inputSize, maxOutputSize, 1);
}


/* hidden debug function */
/* strangely enough, gcc generates faster code when this function is uncommented, even if unused */
int LZ4_compress_fast_force(const char* source, char* dest, int inputSize, int maxOutputSize, int acceleration)
{
    LZ4_stream_t ctx;

    LZ4_resetStream(&ctx);

    if (inputSize < LZ4_64Klimit)
        return LZ4_compress_generic(&ctx, source, dest, inputSize, maxOutputSize, limitedOutput, byU16,                        noDict, noDictIssue, acceleration);
    else
        return LZ4_compress_generic(&ctx, source, dest, inputSize, maxOutputSize, limitedOutput, LZ4_64bits() ? byU32 : byPtr, noDict, noDictIssue, acceleration);
}


/********************************
*  destSize variant
********************************/

static int LZ4_compress_destSize_generic(
                       void* const ctx,
                 const char* const src,
                       char* const dst,
                       int*  const srcSizePtr,
                 const int targetDstSize,
                 const tableType_t tableType)
{
    const BYTE* ip = (const BYTE*) src;
    const BYTE* base = (const BYTE*) src;
    const BYTE* lowLimit = (const BYTE*) src;
    const BYTE* anchor = ip;
    const BYTE* const iend = ip + *srcSizePtr;
    const BYTE* const mflimit = iend - MFLIMIT;
    const BYTE* const matchlimit = iend - LASTLITERALS;

    BYTE* op = (BYTE*) dst;
    BYTE* const oend = op + targetDstSize;
    BYTE* const oMaxLit = op + targetDstSize - 2 /* offset */ - 8 /* because 8+MINMATCH==MFLIMIT */ - 1 /* token */;
    BYTE* const oMaxMatch = op + targetDstSize - (LASTLITERALS + 1 /* token */);
    BYTE* const oMaxSeq = oMaxLit - 1 /* token */;

    U32 forwardH;


    /* Init conditions */
    if (targetDstSize < 1) return 0;                                     /* Impossible to store anything */
    if ((U32)*srcSizePtr > (U32)LZ4_MAX_INPUT_SIZE) return 0;            /* Unsupported input size, too large (or negative) */
    if ((tableType == byU16) && (*srcSizePtr>=LZ4_64Klimit)) return 0;   /* Size too large (not within 64K limit) */
    if (*srcSizePtr<LZ4_minLength) goto _last_literals;                  /* Input too small, no compression (all literals) */

    /* First Byte */
    *srcSizePtr = 0;
    LZ4_putPosition(ip, ctx, tableType, base);
    ip++; forwardH = LZ4_hashPosition(ip, tableType);

    /* Main Loop */
    for ( ; ; )
    {
        const BYTE* match;
        BYTE* token;
        {
            const BYTE* forwardIp = ip;
            unsigned step = 1;
            unsigned searchMatchNb = 1 << LZ4_skipTrigger;

            /* Find a match */
            do {
                U32 h = forwardH;
                ip = forwardIp;
                forwardIp += step;
                step = (searchMatchNb++ >> LZ4_skipTrigger);

                if (unlikely(forwardIp > mflimit))
                    goto _last_literals;

                match = LZ4_getPositionOnHash(h, ctx, tableType, base);
                forwardH = LZ4_hashPosition(forwardIp, tableType);
                LZ4_putPositionOnHash(ip, h, ctx, tableType, base);

            } while ( ((tableType==byU16) ? 0 : (match + MAXD < ip))
                || (LZ4_read32(match) != LZ4_read32(ip)) );
        }

        /* Catch up */
        while ((ip>anchor) && (match > lowLimit) && (unlikely(ip[-1]==match[-1]))) { ip--; match--; }

        {
            /* Encode Literal length */
            unsigned litLength = (unsigned)(ip - anchor);
            token = op++;
            if (op + ((litLength+240)/255) + litLength > oMaxLit)
            {
                /* Not enough space for a last match */
                op--;
                goto _last_literals;
            }
            if (litLength>=RUN_MASK)
            {
                unsigned len = litLength - RUN_MASK;
                *token=(RUN_MASK<<ML_BITS);
                for(; len >= 255 ; len-=255) *op++ = 255;
                *op++ = (BYTE)len;
            }
            else *token = (BYTE)(litLength<<ML_BITS);

            /* Copy Literals */
            LZ4_wildCopy(op, anchor, op+litLength);
            op += litLength;
        }

_next_match:
        /* Encode Offset */
        LZ4_writeLE16(op, (U16)(ip-match)); op+=2;

        /* Encode MatchLength */
        {
            size_t matchLength;

            matchLength = LZ4_count(ip+MINMATCH, match+MINMATCH, matchlimit);

            if (op + ((matchLength+240)/255) > oMaxMatch)
            {
                /* Match description too long : reduce it */
                matchLength = (15-1) + (oMaxMatch-op) * 255;
            }
            //printf("offset %5i, matchLength%5i \n", (int)(ip-match), matchLength + MINMATCH);
            ip += MINMATCH + matchLength;

            if (matchLength>=ML_MASK)
            {
                *token += ML_MASK;
                matchLength -= ML_MASK;
                while (matchLength >= 255) { matchLength-=255; *op++ = 255; }
                *op++ = (BYTE)matchLength;
            }
            else *token += (BYTE)(matchLength);
        }

        anchor = ip;

        /* Test end of block */
        if (ip > mflimit) break;
        if (op > oMaxSeq) break;

        /* Fill table */
        LZ4_putPosition(ip-2, ctx, tableType, base);

        /* Test next position */
        match = LZ4_getPosition(ip, ctx, tableType, base);
        LZ4_putPosition(ip, ctx, tableType, base);
        if ( (match+MAXD>=ip)
            && (LZ4_read32(match)==LZ4_read32(ip)) )
        { token=op++; *token=0; goto _next_match; }

        /* Prepare next loop */
        forwardH = LZ4_hashPosition(++ip, tableType);
    }

_last_literals:
    /* Encode Last Literals */
    {
        size_t lastRunSize = (size_t)(iend - anchor);
        if (op + 1 /* token */ + ((lastRunSize+240)/255) /* litLength */ + lastRunSize /* literals */ > oend)
        {
            /* adapt lastRunSize to fill 'dst' */
            lastRunSize  = (oend-op) - 1;
            lastRunSize -= (lastRunSize+240)/255;
        }
        ip = anchor + lastRunSize;

        if (lastRunSize >= RUN_MASK)
        {
            size_t accumulator = lastRunSize - RUN_MASK;
            *op++ = RUN_MASK << ML_BITS;
            for(; accumulator >= 255 ; accumulator-=255) *op++ = 255;
            *op++ = (BYTE) accumulator;
        }
        else
        {
            *op++ = (BYTE)(lastRunSize<<ML_BITS);
        }
        MEM_CPY(op, anchor, lastRunSize);
        op += lastRunSize;
    }

    /* End */
    *srcSizePtr = (int) (((const char*)ip)-src);
    return (int) (((char*)op)-dst);
}


static int LZ4_compress_destSize_extState (void* state, const char* src, char* dst, int* srcSizePtr, int targetDstSize)
{
    LZ4_resetStream((LZ4_stream_t*)state);

    if (targetDstSize >= LZ4_compressBound(*srcSizePtr))   /* compression success is guaranteed */
    {
        return LZ4_compress_fast_extState(state, src, dst, *srcSizePtr, targetDstSize, 1);
    }
    else
    {
        if (*srcSizePtr < LZ4_64Klimit)
            return LZ4_compress_destSize_generic(state, src, dst, srcSizePtr, targetDstSize, byU16);
        else
            return LZ4_compress_destSize_generic(state, src, dst, srcSizePtr, targetDstSize, LZ4_64bits() ? byU32 : byPtr);
    }
}


int LZ4_compress_destSize(const char* src, char* dst, int* srcSizePtr, int targetDstSize)
{
#if (HEAPMODE)
    void* ctx = ALLOCATOR(1, sizeof(LZ4_stream_t));   /* malloc-calloc always properly aligned */
#else
    LZ4_stream_t ctxBody;
    void* ctx = &ctxBody;
#endif

    int result = LZ4_compress_destSize_extState(ctx, src, dst, srcSizePtr, targetDstSize);

#if (HEAPMODE)
    FREEMEM(ctx);
#endif
    return result;
}



/********************************
*  Streaming functions
********************************/

LZ4_stream_t* LZ4_createStream(void)
{
    LZ4_stream_t* lz4s = (LZ4_stream_t*)ALLOCATOR(8, LZ4_STREAMSIZE_U64);
    LZ4_STATIC_ASSERT(LZ4_STREAMSIZE >= sizeof(LZ4_stream_t_internal));    /* A compilation error here means LZ4_STREAMSIZE is not large enough */
    LZ4_resetStream(lz4s);
    return lz4s;
}

void LZ4_resetStream (LZ4_stream_t* LZ4_stream)
{
    MEM_INIT(LZ4_stream, 0, sizeof(LZ4_stream_t));
}

int LZ4_freeStream (LZ4_stream_t* LZ4_stream)
{
    FREEMEM(LZ4_stream);
    return (0);
}


#define HASH_UNIT sizeof(size_t)
int LZ4_loadDict (LZ4_stream_t* LZ4_dict, const char* dictionary, int dictSize)
{
    LZ4_stream_t_internal* dict = (LZ4_stream_t_internal*) LZ4_dict;
    const BYTE* p = (const BYTE*)dictionary;
    const BYTE* const dictEnd = p + dictSize;
    const BYTE* base;

    if ((dict->initCheck) || (dict->currentOffset > 1 GB))  /* Uninitialized structure, or reuse overflow */
        LZ4_resetStream(LZ4_dict);

    if (dictSize < (int)HASH_UNIT)
    {
        dict->dictionary = NULL;
        dict->dictSize = 0;
        return 0;
    }

    if ((dictEnd - p) > 64 KB) p = dictEnd - 64 KB;
    dict->currentOffset += 64 KB;
    base = p - dict->currentOffset;
    dict->dictionary = p;
    dict->dictSize = (U32)(dictEnd - p);
    dict->currentOffset += dict->dictSize;

    while (p <= dictEnd-HASH_UNIT)
    {
        LZ4_putPosition(p, dict->hashTable, byU32, base);
        p+=3;
    }

    return dict->dictSize;
}


static void LZ4_renormDictT(LZ4_stream_t_internal* LZ4_dict, const BYTE* src)
{
    if ((LZ4_dict->currentOffset > 0x80000000) ||
        ((size_t)LZ4_dict->currentOffset > (size_t)src))   /* address space overflow */
    {
        /* rescale hash table */
        U32 delta = LZ4_dict->currentOffset - 64 KB;
        const BYTE* dictEnd = LZ4_dict->dictionary + LZ4_dict->dictSize;
        int i;
        for (i=0; i<HASH_SIZE_U32; i++)
        {
            if (LZ4_dict->hashTable[i] < delta) LZ4_dict->hashTable[i]=0;
            else LZ4_dict->hashTable[i] -= delta;
        }
        LZ4_dict->currentOffset = 64 KB;
        if (LZ4_dict->dictSize > 64 KB) LZ4_dict->dictSize = 64 KB;
        LZ4_dict->dictionary = dictEnd - LZ4_dict->dictSize;
    }
}


int LZ4_compress_fast_continue (LZ4_stream_t* LZ4_stream, const char* source, char* dest, int inputSize, int maxOutputSize, int acceleration)
{
    LZ4_stream_t_internal* streamPtr = (LZ4_stream_t_internal*)LZ4_stream;
    const BYTE* const dictEnd = streamPtr->dictionary + streamPtr->dictSize;

    const BYTE* smallest = (const BYTE*) source;
    if (streamPtr->initCheck) return 0;   /* Uninitialized structure detected */
    if ((streamPtr->dictSize>0) && (smallest>dictEnd)) smallest = dictEnd;
    LZ4_renormDictT(streamPtr, smallest);
    if (acceleration < 1) acceleration = ACCELERATION_DEFAULT;

    /* Check overlapping input/dictionary space */
    {
        const BYTE* sourceEnd = (const BYTE*) source + inputSize;
        if ((sourceEnd > streamPtr->dictionary) && (sourceEnd < dictEnd))
        {
            streamPtr->dictSize = (U32)(dictEnd - sourceEnd);
            if (streamPtr->dictSize > 64 KB) streamPtr->dictSize = 64 KB;
            if (streamPtr->dictSize < 4) streamPtr->dictSize = 0;
            streamPtr->dictionary = dictEnd - streamPtr->dictSize;
        }
    }

    /* prefix mode : source data follows dictionary */
    if (dictEnd == (const BYTE*)source)
    {
        int result;
        if ((streamPtr->dictSize < 64 KB) && (streamPtr->dictSize < streamPtr->currentOffset))
            result = LZ4_compress_generic(LZ4_stream, source, dest, inputSize, maxOutputSize, limitedOutput, byU32, withPrefix64k, dictSmall, acceleration);
        else
            result = LZ4_compress_generic(LZ4_stream, source, dest, inputSize, maxOutputSize, limitedOutput, byU32, withPrefix64k, noDictIssue, acceleration);
        streamPtr->dictSize += (U32)inputSize;
        streamPtr->currentOffset += (U32)inputSize;
        return result;
    }

    /* external dictionary mode */
    {
        int result;
        if ((streamPtr->dictSize < 64 KB) && (streamPtr->dictSize < streamPtr->currentOffset))
            result = LZ4_compress_generic(LZ4_stream, source, dest, inputSize, maxOutputSize, limitedOutput, byU32, usingExtDict, dictSmall, acceleration);
        else
            result = LZ4_compress_generic(LZ4_stream, source, dest, inputSize, maxOutputSize, limitedOutput, byU32, usingExtDict, noDictIssue, acceleration);
        streamPtr->dictionary = (const BYTE*)source;
        streamPtr->dictSize = (U32)inputSize;
        streamPtr->currentOffset += (U32)inputSize;
        return result;
    }
}


/* Hidden debug function, to force external dictionary mode */
int LZ4_compress_forceExtDict (LZ4_stream_t* LZ4_dict, const char* source, char* dest, int inputSize)
{
    LZ4_stream_t_internal* streamPtr = (LZ4_stream_t_internal*)LZ4_dict;
    int result;
    const BYTE* const dictEnd = streamPtr->dictionary + streamPtr->dictSize;

    const BYTE* smallest = dictEnd;
    if (smallest > (const BYTE*) source) smallest = (const BYTE*) source;
    LZ4_renormDictT((LZ4_stream_t_internal*)LZ4_dict, smallest);

    result = LZ4_compress_generic(LZ4_dict, source, dest, inputSize, 0, notLimited, byU32, usingExtDict, noDictIssue, 1);

    streamPtr->dictionary = (const BYTE*)source;
    streamPtr->dictSize = (U32)inputSize;
    streamPtr->currentOffset += (U32)inputSize;

    return result;
}


int LZ4_saveDict (LZ4_stream_t* LZ4_dict, char* safeBuffer, int dictSize)
{
    LZ4_stream_t_internal* dict = (LZ4_stream_t_internal*) LZ4_dict;
    const BYTE* previousDictEnd = dict->dictionary + dict->dictSize;

    if ((U32)dictSize > 64 KB) dictSize = 64 KB;   /* useless to define a dictionary > 64 KB */
    if ((U32)dictSize > dict->dictSize) dictSize = dict->dictSize;

    MEM_MOVE(safeBuffer, previousDictEnd - dictSize, dictSize);

    dict->dictionary = (const BYTE*)safeBuffer;
    dict->dictSize = (U32)dictSize;

    return dictSize;
}

/* NSIS wrappers. */

int LZ4_Init(lz4_compstream *stream, int level, int dict_size)
{
  int i;
      
  for (i = 0; i < sizeof(stream->LZ4_State); i++)
    *((char *)&stream->LZ4_State + i) = 0;

#ifdef _LZ4_STREAM
#ifdef _LZ4_RINGBUFFER
  stream->LZ4_State.pInBuf = stream->LZ4_State.pRingBufBase;
//  LZ4_resetStream(&stream->LZ4_State.lz4Stream);
#else
  stream->LZ4_State.pInBuf = stream->LZ4_State.pInBufBase[0];
#endif
#else
  #ifdef _LZ4_STREAMDICT
    stream->LZ4_State.pInBuf = stream->LZ4_State.pInBufBase;
  #endif
#endif
  stream->LZ4_State.dictSize = dict_size;

  return LZ4_OK;
}


int LZ4_End(lz4_compstream *stream)
{
  return LZ4_OK;
}

int LZ4_Compress(lz4_compstream *stream, int finish)
{
#ifdef _LZ4_BLOCKONLY // working block only implementation
  if (stream->LZ4_State.pInOverflow && stream->LZ4_State.recurse)
  {
    lz4_compstream tempStream;
    tempStream.avail_in = stream->LZ4_State.inAvail;
    tempStream.next_in = stream->LZ4_State.pInOverflow;
    tempStream.avail_out = stream->avail_out;
    tempStream.next_out = stream->next_out;
    tempStream.LZ4_State.recurse = 0;

    stream->LZ4_State.outBytes = LZ4_Compress(&tempStream, 0);
    FREEMEM(stream->LZ4_State.pInOverflow);
    stream->LZ4_State.pInOverflow = 0;
    stream->LZ4_State.inAvail = 0;
    stream->LZ4_State.recurse = 0;

    stream->next_out += (stream->avail_out - tempStream.avail_out);
    stream->avail_out = tempStream.avail_out;
  }
  while (stream->avail_in)
  {
    int i, shift, inputBytes = stream->avail_in < LZ4_BLOCK_DATA_SIZE ? stream->avail_in : LZ4_BLOCK_DATA_SIZE;
    char *pAvail;

    if (stream->LZ4_State.dictSize == 1 << 20)
      stream->LZ4_State.outBytes = LZ4_compress_HC(stream->next_in, stream->LZ4_State.pCompBuf, inputBytes, LZ4_BLOCK_BUF_SIZE, 9);
    else
      stream->LZ4_State.outBytes = LZ4_compress_default(stream->next_in, stream->LZ4_State.pCompBuf, inputBytes, LZ4_BLOCK_BUF_SIZE);
    if (stream->LZ4_State.outBytes <= 0)
      return LZ4_DATA_ERROR;
    if (stream->avail_out < (unsigned int)stream->LZ4_State.outBytes + LZ4_BLOCK_HEADER_SIZE + (finish ? LZ4_BLOCK_HEADER_SIZE : 0))
    {
      if (finish) return LZ4_DATA_ERROR;
      if (stream->LZ4_State.pInOverflow) FREEMEM(stream->LZ4_State.pInOverflow);
      stream->LZ4_State.pInOverflow = ALLOCATOR(1, stream->avail_in);
      pAvail = stream->LZ4_State.pInOverflow;
      ++stream->LZ4_State.recurse;
      while (stream->avail_in)
        *pAvail++ = *stream->next_in++, --stream->avail_in, ++stream->LZ4_State.inAvail;
      return LZ4_OK;
    }
    stream->next_in += inputBytes;
    stream->avail_in -= inputBytes;

    for (i = 0, shift = 0; i < LZ4_BLOCK_HEADER_SIZE; ++i, shift += 8)
      *stream->next_out++ = (unsigned char)(stream->LZ4_State.outBytes >> shift), --stream->avail_out;

    pAvail = stream->LZ4_State.pCompBuf;
    while (stream->LZ4_State.outBytes)
      *stream->next_out++ = *pAvail++, --stream->avail_out, --stream->LZ4_State.outBytes;
  }
#endif


#ifdef _LZ4_STREAM // working stream implementation

  if (stream->LZ4_State.pInOverflow && stream->LZ4_State.recurse)
  {
    lz4_compstream tempStream;
    LZ4_Init(&tempStream, 1, 0);
    tempStream.avail_in = stream->LZ4_State.inAvail;
    tempStream.next_in = stream->LZ4_State.pInOverflow;
    tempStream.avail_out = stream->avail_out;
    tempStream.next_out = stream->next_out;
    tempStream.LZ4_State.recurse = 0;
    tempStream.LZ4_State.level = stream->LZ4_State.level;
    tempStream.LZ4_State.iRingIndex = stream->LZ4_State.iRingIndex;
#ifdef _LZ4_RINGBUFFER
    tempStream.LZ4_State.pInBuf = stream->LZ4_State.pRingBufBase;
#else
    tempStream.LZ4_State.pInBuf = stream->LZ4_State.pInBufBase[stream->LZ4_State.iRingIndex];
#endif

    stream->LZ4_State.outBytes = LZ4_Compress(&tempStream, 0);
    FREEMEM(stream->LZ4_State.pInOverflow);
    stream->LZ4_State.pInOverflow = 0;
    stream->LZ4_State.inAvail = 0;
    stream->LZ4_State.recurse = 0;

    stream->next_out += (stream->avail_out - tempStream.avail_out);
    stream->avail_out = tempStream.avail_out;
  }
  while (stream->avail_in)
  {
    int inputBytes = stream->avail_in < LZ4_BLOCK_DATA_SIZE ? stream->avail_in : LZ4_BLOCK_DATA_SIZE;

    if (stream->avail_out < (unsigned int)stream->LZ4_State.outBytes + LZ4_BLOCK_HEADER_SIZE + finish ? LZ4_BLOCK_HEADER_SIZE : 0)
    {
      char *pAvail;
      if (finish) return LZ4_DATA_ERROR;
      if (stream->LZ4_State.pInOverflow) FREEMEM(stream->LZ4_State.pInOverflow);
      stream->LZ4_State.pInOverflow = ALLOCATOR(1, stream->avail_in);
      pAvail = stream->LZ4_State.pInOverflow;
      stream->LZ4_State.recurse = 1;
      while (stream->avail_in)
        *pAvail++ = *stream->next_in++, --stream->avail_in, ++stream->LZ4_State.inAvail;
      return LZ4_OK;
    }
    else
    {
      int i, shift;
#ifdef _LZ4_RINGBUFFER
      char* const pInBufPtr = &stream->LZ4_State.pInBuf[stream->LZ4_State.iRingIndex];
#else
      char* const pInBufPtr = stream->LZ4_State.pInBufBase[stream->LZ4_State.iRingIndex];
#endif
      for (i = 0; i < inputBytes; i++)
        *(pInBufPtr + i) = *stream->next_in++, --stream->avail_in;

//      if (stream->LZ4_State.dictSize == 1 << 20)
//        stream->LZ4_State.outBytes = LZ4_compressHC_continue(&stream->LZ4_State.lz4hcStream, pInBufPtr, stream->LZ4_State.pCompBuf, inputBytes);
//      else
        stream->LZ4_State.outBytes = LZ4_compress_fast_continue(&stream->LZ4_State.lz4Stream, pInBufPtr, stream->LZ4_State.pCompBuf, inputBytes, LZ4_BLOCK_BUF_SIZE, stream->LZ4_State.level);
      if (stream->LZ4_State.outBytes <= 0)
        return LZ4_DATA_ERROR;

      for (i = 0, shift = 0; i < LZ4_BLOCK_HEADER_SIZE; ++i, shift += 8)
        *stream->next_out++ = (unsigned char)(stream->LZ4_State.outBytes >> shift), --stream->avail_out;

      for (i = 0; i < stream->LZ4_State.outBytes; i++)
        *stream->next_out++ = stream->LZ4_State.pCompBuf[i], --stream->avail_out;

#ifdef _LZ4_RINGBUFFER
      stream->LZ4_State.iRingIndex += inputBytes;
      if (stream->LZ4_State.iRingIndex >= (LZ4_RING_BUFC_SIZE - LZ4_BLOCK_DATA_SIZE))
        stream->LZ4_State.iRingIndex = 0;
#else
      stream->LZ4_State.iRingIndex = (stream->LZ4_State.iRingIndex + 1) % 2;
#endif
    }
  }
#endif

#ifdef _LZ4_STREAMDICT
  if (stream->LZ4_State.pInOverflow && stream->LZ4_State.recurse)
  {
    lz4_compstream tempStream;
    LZ4_Init(&tempStream, 1, 0);
    tempStream.avail_in = stream->LZ4_State.inAvail;
    tempStream.next_in = stream->LZ4_State.pInOverflow;
    tempStream.avail_out = stream->avail_out;
    tempStream.next_out = stream->next_out;
    tempStream.LZ4_State.recurse = 0;
    tempStream.LZ4_State.level = stream->LZ4_State.level;
    tempStream.LZ4_State.iRingIndex = stream->LZ4_State.iRingIndex;
#ifdef _LZ4_RINGBUFFER
    tempStream.LZ4_State.pInBuf = stream->LZ4_State.pRingBufBase;
#else
    tempStream.LZ4_State.pInBuf = stream->LZ4_State.pInBufBase/*[stream->LZ4_State.iRingIndex]*/;
#endif

    stream->LZ4_State.outBytes = LZ4_Compress(&tempStream, 0);
    FREEMEM(stream->LZ4_State.pInOverflow);
    stream->LZ4_State.pInOverflow = 0;
    stream->LZ4_State.inAvail = 0;
    stream->LZ4_State.recurse = 0;

    stream->next_out += (stream->avail_out - tempStream.avail_out);
    stream->avail_out = tempStream.avail_out;
  }
  while (stream->avail_in)
  {
    int inputBytes = stream->avail_in < LZ4_BLOCK_DATA_SIZE ? stream->avail_in : LZ4_BLOCK_DATA_SIZE;

    if (stream->avail_out < (unsigned int)stream->LZ4_State.outBytes + LZ4_BLOCK_HEADER_SIZE + finish ? LZ4_BLOCK_HEADER_SIZE : 0)
    {
      char *pAvail;
      if (finish) return LZ4_DATA_ERROR;
      if (stream->LZ4_State.pInOverflow) FREEMEM(stream->LZ4_State.pInOverflow);
      stream->LZ4_State.pInOverflow = ALLOCATOR(1, stream->avail_in);
      pAvail = stream->LZ4_State.pInOverflow;
      stream->LZ4_State.recurse = 1;
      while (stream->avail_in)
        *pAvail++ = *stream->next_in++, --stream->avail_in, ++stream->LZ4_State.inAvail;
      return LZ4_OK;
    }
    else
    {
      int i, shift;
#ifdef _LZ4_RINGBUFFER
      char* const pInBufPtr = &stream->LZ4_State.pInBuf[stream->LZ4_State.iRingIndex];
#else
      char* const pInBufPtr = stream->LZ4_State.pInBufBase/*[stream->LZ4_State.iRingIndex]*/;
#endif
      for (i = 0; i < inputBytes; i++)
        *(pInBufPtr + i) = *stream->next_in++, --stream->avail_in;

//      if (stream->LZ4_State.dictSize == 1 << 20)
//        stream->LZ4_State.outBytes = LZ4_compressHC_continue(&stream->LZ4_State.lz4hcStream, pInBufPtr, stream->LZ4_State.pCompBuf, inputBytes);
//      else
        stream->LZ4_State.outBytes = LZ4_compress_fast_continue(&stream->LZ4_State.lz4Stream, pInBufPtr, stream->LZ4_State.pCompBuf, inputBytes, LZ4_BLOCK_BUF_SIZE, stream->LZ4_State.level);
      if (stream->LZ4_State.outBytes <= 0)
        return LZ4_DATA_ERROR;

      LZ4_saveDict(&stream->LZ4_State.lz4Stream, stream->LZ4_State.pDictSave, stream->LZ4_State.outBytes);

      for (i = 0, shift = 0; i < LZ4_BLOCK_HEADER_SIZE; ++i, shift += 8)
        *stream->next_out++ = (unsigned char)(stream->LZ4_State.outBytes >> shift), --stream->avail_out;

      for (i = 0; i < stream->LZ4_State.outBytes; i++)
        *stream->next_out++ = stream->LZ4_State.pCompBuf[i], --stream->avail_out;

#ifdef _LZ4_RINGBUFFER
      stream->LZ4_State.iRingIndex += inputBytes;
      if (stream->LZ4_State.iRingIndex >= (LZ4_RING_BUFC_SIZE - LZ4_BLOCK_DATA_SIZE))
        stream->LZ4_State.iRingIndex = 0;
#else
      stream->LZ4_State.iRingIndex = (stream->LZ4_State.iRingIndex + 1) % 2;
#endif
    }
  }

#endif

  if (finish && !stream->LZ4_State.finish)
  {
    int i;

    if (stream->avail_out < LZ4_BLOCK_HEADER_SIZE) return LZ4_DATA_ERROR;
    for (i = 0; i < LZ4_BLOCK_HEADER_SIZE; ++i)
      *stream->next_out++ = 0, --stream->avail_out;

    stream->LZ4_State.finish = 1;
  }
  return LZ4_OK;
}

#endif   /* LZ4_COMMONDEFS_ONLY */
