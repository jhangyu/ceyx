/*****************************************************************************/
// Copyright 2006-2007 Adobe Systems Incorporated
// All Rights Reserved.
//
// NOTICE:  Adobe permits you to use, modify, and distribute this file in
// accordance with the terms of the Adobe license agreement accompanying it.
/*****************************************************************************/

/* $Id: //mondo/dng_sdk_1_4/dng_sdk/source/dng_lossless_jpeg.cpp#2 $ */ 
/* $DateTime: 2012/06/01 07:28:57 $ */
/* $Change: 832715 $ */
/* $Author: tknoll $ */
 
/*****************************************************************************/

// Lossless JPEG code adapted from:

/* Copyright (C) 1991, 1992, Thomas G. Lane.
 * Part of the Independent JPEG Group's software.
 * See the file Copyright for more details.
 *
 * Copyright (c) 1993 Brian C. Smith, The Regents of the University
 * of California
 * All rights reserved.
 * 
 * Copyright (c) 1994 Kongji Huang and Brian C. Smith.
 * Cornell University
 * All rights reserved.
 * 
 * Permission to use, copy, modify, and distribute this software and its
 * documentation for any purpose, without fee, and without written agreement is
 * hereby granted, provided that the above copyright notice and the following
 * two paragraphs appear in all copies of this software.
 * 
 * IN NO EVENT SHALL CORNELL UNIVERSITY BE LIABLE TO ANY PARTY FOR
 * DIRECT, INDIRECT, SPECIAL, INCIDENTAL, OR CONSEQUENTIAL DAMAGES ARISING OUT
 * OF THE USE OF THIS SOFTWARE AND ITS DOCUMENTATION, EVEN IF CORNELL
 * UNIVERSITY HAS BEEN ADVISED OF THE POSSIBILITY OF SUCH DAMAGE.
 * 
 * CORNELL UNIVERSITY SPECIFICALLY DISCLAIMS ANY WARRANTIES,
 * INCLUDING, BUT NOT LIMITED TO, THE IMPLIED WARRANTIES OF MERCHANTABILITY
 * AND FITNESS FOR A PARTICULAR PURPOSE.  THE SOFTWARE PROVIDED HEREUNDER IS
 * ON AN "AS IS" BASIS, AND CORNELL UNIVERSITY HAS NO OBLIGATION TO
 * PROVIDE MAINTENANCE, SUPPORT, UPDATES, ENHANCEMENTS, OR MODIFICATIONS.
 */
 
/*****************************************************************************/

#include "dng_lossless_jpeg.h"

#include "dng_assertions.h"
#include "dng_exceptions.h"
#include "dng_host.h"
#include "dng_memory.h"
#include "dng_parallel_items.h"
#include "dng_stream.h"
#include "dng_tag_codes.h"
#include "dng_utils.h"

#include <algorithm>
#include <cstdint>
#include <condition_variable>
#include <cstring>
#include <deque>
#include <exception>
#include <mutex>
#include <vector>

/*****************************************************************************/

// This module contains routines that should be as fast as possible, even
// at the expense of slight code size increases.

#include "dng_fast_module.h"

/*****************************************************************************/

// The qSupportCanon_sRAW stuff not actually required for DNG support, but
// only included to allow this code to be used on Canon sRAW files.

#ifndef qSupportCanon_sRAW
#define qSupportCanon_sRAW 1
#endif

// The qSupportHasselblad_3FR stuff not actually required for DNG support, but
// only included to allow this code to be used on Hasselblad 3FR files.

#ifndef qSupportHasselblad_3FR
#define qSupportHasselblad_3FR 1
#endif

/*****************************************************************************/

// Bits the one-lookup difference decode reads (see HuffmanTable).

static const int32 kDifferenceLookupBits = 12;

/*****************************************************************************/

/*
 * One of the following structures is created for each huffman coding
 * table.  We use the same structure for encoding and decoding, so there
 * may be some extra fields for encoding that aren't used in the decoding
 * and vice-versa.
 */
 
struct HuffmanTable
	{
	
    /*
     * These two fields directly represent the contents of a JPEG DHT
     * marker
     */
    uint8 bits[17];
    uint8 huffval[256];

    /*
     * The remaining fields are computed from the above to allow more
     * efficient coding and decoding.  These fields should be considered
     * private to the Huffman compression & decompression modules.
     */

    uint16 mincode[17];
    int32 maxcode[18];
    int16 valptr[17];
    int32 numbits[256];
    int32 value[256];

    // Indexed by the next kDifferenceLookupBits bits of the stream: the bit
    // count of a Huffman code plus its difference bits, and the extended
    // difference they decode to. A zero length means the code and its
    // difference bits do not both fit in the lookup bits (or the symbol is
    // 16): the decoder then takes the bit-by-bit path.
    uint8 differenceLength[1 << kDifferenceLookupBits];
    int16 differenceValue[1 << kDifferenceLookupBits];

    uint16 ehufco[256];
    int8 ehufsi[256];
    
	};

/*****************************************************************************/

// Computes the derived fields in the Huffman table structure.
 
static void FixHuffTbl (HuffmanTable *htbl)
	{
	
	int32 l;
	int32 i;
	
	const uint32 bitMask [] =
		{
		0xffffffff, 0x7fffffff, 0x3fffffff, 0x1fffffff,
        0x0fffffff, 0x07ffffff, 0x03ffffff, 0x01ffffff,
        0x00ffffff, 0x007fffff, 0x003fffff, 0x001fffff,
        0x000fffff, 0x0007ffff, 0x0003ffff, 0x0001ffff,
        0x0000ffff, 0x00007fff, 0x00003fff, 0x00001fff,
        0x00000fff, 0x000007ff, 0x000003ff, 0x000001ff,
        0x000000ff, 0x0000007f, 0x0000003f, 0x0000001f,
        0x0000000f, 0x00000007, 0x00000003, 0x00000001
        };
        
    // Figure C.1: make table of Huffman code length for each symbol
    // Note that this is in code-length order.

	int8 huffsize [257];
	
    int32 p = 0;
    
	for (l = 1; l <= 16; l++)
    	{
    	
        for (i = 1; i <= (int32) htbl->bits [l]; i++)
            huffsize [p++] = (int8) l;

    	}
    	
    huffsize [p] = 0;
    
    int32 lastp = p;

	// Figure C.2: generate the codes themselves
	// Note that this is in code-length order.

	uint16 huffcode [257];
	
	uint32 code = 0;
    
    int32 si = huffsize [0];
    
    p = 0;
    
    while (huffsize [p])
    	{
    	
        while (((int32) huffsize [p]) == si) 
        	{
            huffcode [p++] = (uint16) code;
            code++;
        	}
        	
        // A table with more codes of a length than the length holds
        // (an over-full table) has codes that do not fit in their
        // length, which index past the lookup tables below.
        
        if (code > (1u << si))
        	{
            ThrowBadFormat ("Huffman table with more codes than their lengths hold");
        	}
        
        code <<= 1;
        
        si++;
        
    	}

    // Figure C.3: generate encoding tables
    // These are code and size indexed by symbol value
    // Set any codeless symbols to have code length 0; this allows
    // EmitBits to detect any attempt to emit such symbols.

    memset (htbl->ehufsi, 0, sizeof (htbl->ehufsi));

    for (p = 0; p < lastp; p++)
    	{
    	
        htbl->ehufco [htbl->huffval [p]] = huffcode [p];
        htbl->ehufsi [htbl->huffval [p]] = huffsize [p];
        
    	}
    
	// Figure F.15: generate decoding tables
 
	p = 0;
	
    for (l = 1; l <= 16; l++)
    	{
    	
        if (htbl->bits [l])
        	{
        	
            htbl->valptr  [l] = (int16) p;
            htbl->mincode [l] = huffcode [p];
            
            p += htbl->bits [l];
            
            htbl->maxcode [l] = huffcode [p - 1];
            
        	}
        	
        else 
        	{
            htbl->maxcode [l] = -1;
        	}

    	}

    // We put in this value to ensure HuffDecode terminates.

    htbl->maxcode[17] = 0xFFFFFL;

    // Build the numbits, value lookup tables.
    // These table allow us to gather 8 bits from the bits stream,
    // and immediately lookup the size and value of the huffman codes.
    // If size is zero, it means that more than 8 bits are in the huffman
    // code (this happens about 3-4% of the time).

    memset (htbl->numbits, 0, sizeof (htbl->numbits));
    
	for (p = 0; p < lastp; p++)
		{
		
        int32 size = huffsize [p];
        
        if (size <= 8)
        	{
        	
            int32 value = htbl->huffval [p];
            
            code = huffcode [p];
            
            int32 ll = code << (8  -size);
            
     		int32 ul = (size < 8 ? ll | bitMask [24 + size]
     						     : ll);

			if (ul >= static_cast<int32> (sizeof(htbl->numbits) / sizeof (htbl->numbits [0])) ||
				ul >= static_cast<int32> (sizeof(htbl->value  ) / sizeof (htbl->value	[0])))
				{
				ThrowBadFormat ();
				}
				
            for (i = ll; i <= ul; i++)
            	{
                htbl->numbits [i] = size;
                htbl->value   [i] = value;
           		}

			}

		}

	// Build the one-lookup difference table: every stream prefix that starts
	// with a complete code of symbol s followed by its s difference bits,
	// within kDifferenceLookupBits bits. Symbols of 16 or more keep the
	// bit-by-bit path.

	memset (htbl->differenceLength, 0, sizeof (htbl->differenceLength));

	for (p = 0; p < lastp; p++)
		{

		const int32 size   = huffsize [p];
		const int32 symbol = htbl->huffval [p];
		const int32 length = size + symbol;

		if (symbol >= 16 ||
			length > kDifferenceLookupBits)
			{
			continue;
			}

		const int32 freeBits = kDifferenceLookupBits - length;

		for (int32 bitsValue = 0; bitsValue < (1 << symbol); bitsValue++)
			{

			int32 difference = 0;

			if (symbol)
				{

				// HuffExtend.

				difference = bitsValue;

				if (difference < (0x08000 >> (16 - symbol)))
					{
					difference += 1 - (1 << symbol);
					}

				}

			const int32 first = ((huffcode [p] << symbol) | bitsValue) << freeBits;

			for (i = first; i < first + (1 << freeBits); i++)
				{
				htbl->differenceLength [i] = (uint8) length;
				htbl->differenceValue  [i] = (int16) difference;
				}

			}

		}

	}

/*****************************************************************************/

/*
 * The following structure stores basic information about one component.
 */
 
struct JpegComponentInfo
	{
	
    /*
     * These values are fixed over the whole image.
     * They are read from the SOF marker.
     */
    int16 componentId;		/* identifier for this component (0..255) */
    int16 componentIndex;	/* its index in SOF or cPtr->compInfo[]   */

    /*
     * Downsampling is not normally used in lossless JPEG, although
     * it is permitted by the JPEG standard (DIS). We set all sampling 
     * factors to 1 in this program.
     */
    int16 hSampFactor;		/* horizontal sampling factor */
    int16 vSampFactor;		/* vertical sampling factor   */

    /*
     * Huffman table selector (0..3). The value may vary
     * between scans. It is read from the SOS marker.
     */
    int16 dcTblNo;

	};

/*
 * One of the following structures is used to pass around the
 * decompression information.
 */
 
struct DecompressInfo
	{
	
    /*
     * Image width, height, and image data precision (bits/sample)
     * These fields are set by ReadFileHeader or ReadScanHeader
     */ 
    int32 imageWidth;
    int32 imageHeight;
    int32 dataPrecision;

    /*
     * compInfo[i] describes component that appears i'th in SOF
     * numComponents is the # of color components in JPEG image.
     */
    JpegComponentInfo *compInfo;
    int16 numComponents;

    /*
     * *curCompInfo[i] describes component that appears i'th in SOS.
     * compsInScan is the # of color components in current scan.
     */
    JpegComponentInfo *curCompInfo[4];
    int16 compsInScan;

    /*
     * MCUmembership[i] indexes the i'th component of MCU into the
     * curCompInfo array.
     */
    int16 MCUmembership[10];

    /*
     * ptrs to Huffman coding tables, or NULL if not defined
     */
    HuffmanTable *dcHuffTblPtrs[4];

    /* 
     * prediction selection value (PSV) and point transform parameter (Pt)
     */
    int32 Ss;
    int32 Pt;

    /*
     * In lossless JPEG, restart interval shall be an integer
     * multiple of the number of MCU in a MCU row.
     */
    int32 restartInterval;/* MCUs per restart interval, 0 = no restart */
    int32 restartInRows; /*if > 0, MCU rows per restart interval; 0 = no restart*/

    /*
     * these fields are private data for the entropy decoder
     */
    int32 restartRowsToGo;	/* MCUs rows left in this restart interval */
    int16 nextRestartNum;	/* # of next RSTn marker (0..7) */
    
	};

/*****************************************************************************/

// An MCU (minimum coding unit) is an array of samples.

typedef uint16 ComponentType; 		// the type of image components

typedef ComponentType *MCU;  		// MCU - array of samples

// The unstuffed scan of the parallel decode (DecodeImageParallel).

class ScanBits;

/*****************************************************************************/

class dng_lossless_decoder
	{
	
	private:
	
		dng_stream *fStream;		// Input data.

		// The whole input when the stream is one memory block (Data ()), else
		// NULL; the bit buffer then reads it directly, at fDataPosition, which
		// stands for the stream position from the start of the scan to its end
		// (FinishRead) except inside ProcessRestart.

		const uint8 *fData;
		uint64 fDataLength;
		uint64 fDataPosition;

		// fData when the caller lets the decoder overwrite it (the parallel
		// decode unstuffs the scan in place), else NULL.

		uint8 *fWritableData;
		
		dng_spooler *fSpooler;		// Output data.
				
		bool fBug16;				// Decode data with the "16-bit" bug.

		dng_memory_data huffmanBuffer [4];
		
		dng_memory_data compInfoBuffer;
		
		DecompressInfo info;
		
		dng_memory_data mcuBuffer1;
		dng_memory_data mcuBuffer2;
		dng_memory_data mcuBuffer3;
		dng_memory_data mcuBuffer4;
	
		MCU *mcuROW1;
		MCU *mcuROW2;
		
		uint64 getBuffer;			// current bit-extraction buffer
		int32 bitsLeft;				// # of unused bits in it
				
		#if qSupportHasselblad_3FR
		bool fHasselblad3FR;
		#endif

	public:
	
		dng_lossless_decoder (dng_stream *stream,
						      dng_spooler *spooler,
						      bool bug16,
						      bool streamDataWritable);
	
		void StartRead (uint32 &imageWidth,
						uint32 &imageHeight,
						uint32 &imageChannels);

		void FinishRead (dng_host &host);

	private:

		uint8 GetJpegChar ()
			{
			return fStream->Get_uint8 ();
			}
			
		void UnGetJpegChar ()
			{
			fStream->SetReadPosition (fStream->Position () - 1);
			}
			
		uint16 Get2bytes ();
	
		void SkipVariable ();

		void GetDht ();

		void GetDri ();

		void GetApp0 ();

		void GetSof (int32 code);

		void GetSos ();

		void GetSoi ();
		
		int32 NextMarker ();

		JpegMarker ProcessTables ();
		
		void ReadFileHeader ();

		int32 ReadScanHeader ();

		void DecoderStructInit ();

		void HuffDecoderInit ();

		void ProcessRestart ();

		int32 QuickPredict (int32 col,
						    int32 curComp,
						    MCU *curRowBuf,
						    MCU *prevRowBuf);

		void FillBitBuffer (int32 nbits);

		int32 show_bits8 ();

		void flush_bits (int32 nbits);

		int32 get_bits (int32 nbits);

		int32 get_bit ();

		int32 HuffDecode (HuffmanTable *htbl);

		void HuffExtend (int32 &x, int32 s);

		int32 DecodeDifference (HuffmanTable *htbl);

		int32 DecodeDifferenceBitwise (HuffmanTable *htbl);

		void PmPutRow (MCU *buf,
					   int32 numComp,
					   int32 numCol,
					   int32 row);

		void DecodeFirstRow (MCU *curRowBuf);

		void DecodeImage ();

		bool CanDecodeParallel (uint32 threads) const;

		void DecodeImageParallel (dng_host &host,
								  const ScanBits &bits,
								  uint32 threads);
		
		// Hidden copy constructor and assignment operator.
		
		dng_lossless_decoder (const dng_lossless_decoder &decoder);
		
		dng_lossless_decoder & operator= (const dng_lossless_decoder &decoder);
		
	};

/*****************************************************************************/

dng_lossless_decoder::dng_lossless_decoder (dng_stream *stream,
									        dng_spooler *spooler,
									        bool bug16,
									        bool streamDataWritable)
									
	:	fStream  (stream )
	,	fData    ((const uint8 *) stream->Data ())
	,	fDataLength (stream->Length ())
	,	fDataPosition (0)
	,	fWritableData (streamDataWritable ? (uint8 *) stream->Data () : NULL)
	,	fSpooler (spooler)
	,	fBug16   (bug16  )
	
	,	compInfoBuffer ()
	,	info           ()
	,	mcuBuffer1     ()
	,	mcuBuffer2     ()
	,	mcuBuffer3     ()
	,	mcuBuffer4     ()
	,	mcuROW1		   (NULL)
	,	mcuROW2		   (NULL)
	,	getBuffer      (0)
	,	bitsLeft	   (0)
	
	#if qSupportHasselblad_3FR
	,	fHasselblad3FR (false)
	#endif
	
	{
	
	memset (&info, 0, sizeof (info));
	
	}

/*****************************************************************************/

uint16 dng_lossless_decoder::Get2bytes ()
	{
	
    uint16 a = GetJpegChar ();
    
    return (uint16) ((a << 8) + GetJpegChar ());
    
	}

/*****************************************************************************/

/*
 *--------------------------------------------------------------
 *
 * SkipVariable --
 *
 *	Skip over an unknown or uninteresting variable-length marker
 *
 * Results:
 *	None.
 *
 * Side effects:
 *	Bitstream is parsed over marker.
 *
 *
 *--------------------------------------------------------------
 */
 
void dng_lossless_decoder::SkipVariable ()
	{
	
    uint32 length = Get2bytes () - 2;
    
    fStream->Skip (length);

	}

/*****************************************************************************/

/*
 *--------------------------------------------------------------
 *
 * GetDht --
 *
 *	Process a DHT marker
 *
 * Results:
 *	None
 *
 * Side effects:
 *	A huffman table is read.
 *	Exits on error.
 *
 *--------------------------------------------------------------
 */
 
void dng_lossless_decoder::GetDht ()
	{
	
    int32 length = Get2bytes () - 2;
    
    while (length > 0)
    	{

		int32 index = GetJpegChar ();
	    
		if (index < 0 || index >= 4)
			{
		    ThrowBadFormat ();
			}

		HuffmanTable *&htblptr = info.dcHuffTblPtrs [index];

		if (htblptr == NULL)
			{
			
			huffmanBuffer [index] . Allocate (sizeof (HuffmanTable));
			
		    htblptr = (HuffmanTable *) huffmanBuffer [index] . Buffer ();
		    
			}

		htblptr->bits [0] = 0;
		
	    int32 count = 0;
	    
		for (int32 i = 1; i <= 16; i++)
			{
			
		    htblptr->bits [i] = GetJpegChar ();
		    
		    count += htblptr->bits [i];
		    
			}

		if (count > 256) 
			{
		    ThrowBadFormat ();
			}

		for (int32 j = 0; j < count; j++)
			{
			
		    htblptr->huffval [j] = GetJpegChar ();
		    
		    }

		length -= 1 + 16 + count;

	    }
	    
	}

/*****************************************************************************/

/*
 *--------------------------------------------------------------
 *
 * GetDri --
 *
 *	Process a DRI marker
 *
 * Results:
 *	None
 *
 * Side effects:
 *	Exits on error.
 *	Bitstream is parsed.
 *
 *--------------------------------------------------------------
 */

void dng_lossless_decoder::GetDri ()
	{
	
    if (Get2bytes () != 4)
    	{
		ThrowBadFormat ();
		}
    
    info.restartInterval = Get2bytes ();

	}

/*****************************************************************************/

/*
 *--------------------------------------------------------------
 *
 * GetApp0 --
 *
 *	Process an APP0 marker.
 *
 * Results:
 *	None
 *
 * Side effects:
 *	Bitstream is parsed
 *
 *--------------------------------------------------------------
 */

void dng_lossless_decoder::GetApp0 ()
	{

	SkipVariable ();
	
	}

/*****************************************************************************/

/*
 *--------------------------------------------------------------
 *
 * GetSof --
 *
 *	Process a SOFn marker
 *
 * Results:
 *	None.
 *
 * Side effects:
 *	Bitstream is parsed
 *	Exits on error
 *	info structure is filled in
 *
 *--------------------------------------------------------------
 */
 
void dng_lossless_decoder::GetSof (int32 /*code*/)
	{
	
    int32 length = Get2bytes ();

    info.dataPrecision = GetJpegChar ();
    info.imageHeight   = Get2bytes   ();
    info.imageWidth    = Get2bytes   ();
    info.numComponents = GetJpegChar ();

    // We don't support files in which the image height is initially
    // specified as 0 and is later redefined by DNL.  As long as we
    // have to check that, might as well have a general sanity check.
     
    if ((info.imageHeight   <= 0) ||
		(info.imageWidth    <= 0) || 
		(info.numComponents <= 0))
		{
		ThrowBadFormat ();
    	}

	// Lossless JPEG specifies data precision to be from 2 to 16 bits/sample.

	const int32 MinPrecisionBits = 2;
	const int32 MaxPrecisionBits = 16;

    if ((info.dataPrecision < MinPrecisionBits) ||
        (info.dataPrecision > MaxPrecisionBits))
        {
		ThrowBadFormat ();
    	}
    	
    // Check length of tag.

    if (length != (info.numComponents * 3 + 8))
    	{
		ThrowBadFormat ();
    	}
    	
    // Allocate per component info.
    
    // We can cast info.numComponents to a uint32 because the check above
    // guarantees that it cannot be negative.

    compInfoBuffer.Allocate (static_cast<uint32> (info.numComponents),
                             sizeof (JpegComponentInfo));
    
    info.compInfo = (JpegComponentInfo *) compInfoBuffer.Buffer ();
    							 
    // Read in the per compent info.

    for (int32 ci = 0; ci < info.numComponents; ci++)
    	{
    	
   		JpegComponentInfo *compptr = &info.compInfo [ci];
   		
		compptr->componentIndex = (int16) ci;
		
		compptr->componentId = GetJpegChar ();
		
    	int32 c = GetJpegChar ();
    	
		compptr->hSampFactor = (int16) ((c >> 4) & 15);
		compptr->vSampFactor = (int16) ((c     ) & 15);
		
        (void) GetJpegChar ();   /* skip Tq */
        
    	}

	}

/*****************************************************************************/

/*
 *--------------------------------------------------------------
 *
 * GetSos --
 *
 *	Process a SOS marker
 *
 * Results:
 *	None.
 *
 * Side effects:
 *	Bitstream is parsed.
 *	Exits on error.
 *
 *--------------------------------------------------------------
 */

void dng_lossless_decoder::GetSos ()
	{
	
    int32 length = Get2bytes ();

    // Get the number of image components.

    int32 n = GetJpegChar ();
    info.compsInScan = (int16) n;
    
    // Check length.
    
    length -= 3;

    if (length != (n * 2 + 3) || n < 1 || n > 4)
    	{
		ThrowBadFormat ();
		}
	
	// Find index and huffman table for each component.

    for (int32 i = 0; i < n; i++)
    	{
    	
 		int32 cc = GetJpegChar ();
		int32 c  = GetJpegChar ();
		
 		int32 ci;
 		
		for (ci = 0; ci < info.numComponents; ci++)
			{
			
		    if (cc == info.compInfo[ci].componentId)
		    	{
				break;
		    	}
		    	
		    }

		if (ci >= info.numComponents) 
			{
		    ThrowBadFormat ();
			}

    	JpegComponentInfo *compptr = &info.compInfo [ci];
    	
		info.curCompInfo [i] = compptr;
		
		compptr->dcTblNo = (int16) ((c >> 4) & 15);
		
	    }

    // Get the PSV, skip Se, and get the point transform parameter.

    info.Ss = GetJpegChar (); 
    
    (void) GetJpegChar ();
    
    info.Pt = GetJpegChar () & 0x0F;
    
	}

/*****************************************************************************/

/*
 *--------------------------------------------------------------
 *
 * GetSoi --
 *
 *	Process an SOI marker
 *
 * Results:
 *	None.
 *
 * Side effects:
 *	Bitstream is parsed.
 *	Exits on error.
 *
 *--------------------------------------------------------------
 */

void dng_lossless_decoder::GetSoi ()
	{

    // Reset all parameters that are defined to be reset by SOI
     
    info.restartInterval = 0;
    
	}

/*****************************************************************************/

/*
 *--------------------------------------------------------------
 *
 * NextMarker --
 *
 *      Find the next JPEG marker Note that the output might not
 *	be a valid marker code but it will never be 0 or FF
 *
 * Results:
 *	The marker found.
 *
 * Side effects:
 *	Bitstream is parsed.
 *
 *--------------------------------------------------------------
 */

int32 dng_lossless_decoder::NextMarker ()
	{
	
    int32 c;

    do
    	{

		// skip any non-FF bytes
		
		do 
			{
	   		c = GetJpegChar ();
			}
		while (c != 0xFF);
		
		// skip any duplicate FFs, since extra FFs are legal
		
		do 
			{
			c = GetJpegChar();
			} 
		while (c == 0xFF);
		
		}
	while (c == 0);		// repeat if it was a stuffed FF/00

    return c;
    
	}

/*****************************************************************************/

/*
 *--------------------------------------------------------------
 *
 * ProcessTables --
 *
 *	Scan and process JPEG markers that can appear in any order
 *	Return when an SOI, EOI, SOFn, or SOS is found
 *
 * Results:
 *	The marker found.
 *
 * Side effects:
 *	Bitstream is parsed.
 *
 *--------------------------------------------------------------
 */

JpegMarker dng_lossless_decoder::ProcessTables ()
	{
	
    while (true)
    	{
    
		int32 c = NextMarker ();
	
		switch (c)
			{
			
			case M_SOF0:
			case M_SOF1:
			case M_SOF2:
			case M_SOF3:
			case M_SOF5:
			case M_SOF6:
			case M_SOF7:
			case M_JPG:
			case M_SOF9:
			case M_SOF10:
			case M_SOF11:
			case M_SOF13:
			case M_SOF14:
			case M_SOF15:
			case M_SOI:
			case M_EOI:
			case M_SOS:
			    return (JpegMarker) c;

			case M_DHT:
			    GetDht ();
			    break;

			case M_DQT:
			    break;

			case M_DRI:
			    GetDri ();
			    break;

			case M_APP0:
			    GetApp0 ();
			    break;

			case M_RST0:	// these are all parameterless
			case M_RST1:
			case M_RST2:
			case M_RST3:
			case M_RST4:
			case M_RST5:
			case M_RST6:
			case M_RST7:
			case M_TEM:
			    break;

			default:		// must be DNL, DHP, EXP, APPn, JPGn, COM, or RESn
			    SkipVariable ();
			    break;
			    
			}
			
    	}

    	return M_ERROR;
	}

/*****************************************************************************/

/*
 *--------------------------------------------------------------
 *
 * ReadFileHeader --
 *
 *	Initialize and read the stream header (everything through
 *	the SOF marker).
 *
 * Results:
 *	None
 *
 * Side effects:
 *	Exit on error.
 *
 *--------------------------------------------------------------
 */
 
void dng_lossless_decoder::ReadFileHeader ()
	{
	
    // Demand an SOI marker at the start of the stream --- otherwise it's
    // probably not a JPEG stream at all.

    int32 c  = GetJpegChar ();
    int32 c2 = GetJpegChar ();
    
    if ((c != 0xFF) || (c2 != M_SOI)) 
    	{
		ThrowBadFormat ();
    	}
    	
    // OK, process SOI

    GetSoi ();

    // Process markers until SOF

    c = ProcessTables ();

    switch (c)
    	{
    	
		case M_SOF0:
		case M_SOF1:
		case M_SOF3:
			GetSof (c);
			break;

    	default:
			ThrowBadFormat ();
			break;
			
    	}

	}

/*****************************************************************************/

/*
 *--------------------------------------------------------------
 *
 * ReadScanHeader --
 *
 *	Read the start of a scan (everything through the SOS marker).
 *
 * Results:
 *	1 if find SOS, 0 if find EOI
 *
 * Side effects:
 *	Bitstream is parsed, may exit on errors.
 *
 *--------------------------------------------------------------
 */

int32 dng_lossless_decoder::ReadScanHeader ()
	{

    // Process markers until SOS or EOI

    int32 c = ProcessTables ();

    switch (c)
    	{
    	
		case M_SOS:
			GetSos ();
			return 1;

    	case M_EOI:
			return 0;

    	default:
			ThrowBadFormat ();
			break;
			
    	}
    	
    return 0;
    
	}

/*****************************************************************************/

/*
 *--------------------------------------------------------------
 *
 * DecoderStructInit --
 *
 *	Initalize the rest of the fields in the decompression
 *	structure.
 *
 * Results:
 *	None.
 *
 * Side effects:
 *	None.
 *
 *--------------------------------------------------------------
 */

void dng_lossless_decoder::DecoderStructInit ()
	{
	
	int32 ci;
	
	#if qSupportCanon_sRAW
	
	bool canon_sRAW = (info.numComponents == 3) &&
					  (info.compInfo [0].hSampFactor == 2) &&
					  (info.compInfo [1].hSampFactor == 1) &&
					  (info.compInfo [2].hSampFactor == 1) &&
					  (info.compInfo [0].vSampFactor == 1) &&
					  (info.compInfo [1].vSampFactor == 1) &&
					  (info.compInfo [2].vSampFactor == 1) &&
					  (info.dataPrecision == 15) &&
					  (info.Ss == 1) &&
					  ((info.imageWidth & 1) == 0);
					  
	bool canon_sRAW2 = (info.numComponents == 3) &&
					   (info.compInfo [0].hSampFactor == 2) &&
					   (info.compInfo [1].hSampFactor == 1) &&
					   (info.compInfo [2].hSampFactor == 1) &&
					   (info.compInfo [0].vSampFactor == 2) &&
					   (info.compInfo [1].vSampFactor == 1) &&
					   (info.compInfo [2].vSampFactor == 1) &&
					   (info.dataPrecision == 15) &&
					   (info.Ss == 1) &&
					   ((info.imageWidth  & 1) == 0) &&
					   ((info.imageHeight & 1) == 0);
					   
	if (!canon_sRAW && !canon_sRAW2)
	
	#endif
	
		{
	
		// Check sampling factor validity.

		for (ci = 0; ci < info.numComponents; ci++)
			{
			
			JpegComponentInfo *compPtr = &info.compInfo [ci];
			
			if (compPtr->hSampFactor != 1 ||
				compPtr->vSampFactor != 1) 
				{
				ThrowBadFormat ();
				}
		
			}
			
		}
	
    // Prepare array describing MCU composition.

	if (info.compsInScan < 0 || 
		info.compsInScan > 4)
		{
    	ThrowBadFormat ();
		}

	for (ci = 0; ci < info.compsInScan; ci++)
		{
        info.MCUmembership [ci] = (int16) ci;
		}

	// Initialize mucROW1 and mcuROW2 which buffer two rows of
    // pixels for predictor calculation.
    
	// This multiplication cannot overflow because info.compsInScan is
	// guaranteed to be between 0 and 4 inclusive (see checks above).

	int32 mcuSize = info.compsInScan * (uint32) sizeof (ComponentType);
	
	mcuBuffer1.Allocate (info.imageWidth, sizeof (MCU));
	mcuBuffer2.Allocate (info.imageWidth, sizeof (MCU));
	
	mcuROW1 = (MCU *) mcuBuffer1.Buffer ();
	mcuROW2 = (MCU *) mcuBuffer2.Buffer ();
	
	mcuBuffer3.Allocate (info.imageWidth, mcuSize);
	mcuBuffer4.Allocate (info.imageWidth, mcuSize);
 	
 	mcuROW1 [0] = (ComponentType *) mcuBuffer3.Buffer ();
 	mcuROW2 [0] = (ComponentType *) mcuBuffer4.Buffer ();
 	
 	for (int32 j = 1; j < info.imageWidth; j++)
 		{
 		
 		mcuROW1 [j] = mcuROW1 [j - 1] + info.compsInScan;
 		mcuROW2 [j] = mcuROW2 [j - 1] + info.compsInScan;
 	
 		}
 	
	}

/*****************************************************************************/

/*
 *--------------------------------------------------------------
 *
 * HuffDecoderInit --
 *
 *	Initialize for a Huffman-compressed scan.
 *	This is invoked after reading the SOS marker.
 *
 * Results:
 *	None
 *
 * Side effects:
 *	None.
 *
 *--------------------------------------------------------------
 */

void dng_lossless_decoder::HuffDecoderInit ()
	{
	
    // Initialize bit parser state
 
 	getBuffer = 0;
    bitsLeft  = 0;
    
    // Prepare Huffman tables.

    for (int16 ci = 0; ci < info.compsInScan; ci++)
    	{
    	
		JpegComponentInfo *compptr = info.curCompInfo [ci];
		
		// Make sure requested tables are present
		
		if (compptr->dcTblNo < 0 || compptr->dcTblNo > 3)
			{
			ThrowBadFormat ();
			}

		if (info.dcHuffTblPtrs [compptr->dcTblNo] == NULL) 
			{ 
	    	ThrowBadFormat ();
			}

		// Compute derived values for Huffman tables.
		// We may do this more than once for same table, but it's not a
		// big deal

		FixHuffTbl (info.dcHuffTblPtrs [compptr->dcTblNo]);

	    }

   	// Initialize restart stuff

	info.restartInRows   = info.restartInterval / info.imageWidth;
    info.restartRowsToGo = info.restartInRows;
    info.nextRestartNum  = 0;
    
	}

/*****************************************************************************/

/*
 *--------------------------------------------------------------
 *
 * ProcessRestart --
 *
 *	Check for a restart marker & resynchronize decoder.
 *
 * Results:
 *	None.
 *
 * Side effects:
 *	BitStream is parsed, bit buffer is reset, etc.
 *
 *--------------------------------------------------------------
 */

void dng_lossless_decoder::ProcessRestart ()
	{
	
	if (fData)
		{
		fStream->SetReadPosition (fDataPosition);
		}

	// Throw away and unused odd bits in the bit buffer.

	fStream->SetReadPosition (fStream->Position () - bitsLeft / 8);
	
	bitsLeft  = 0;
	getBuffer = 0;
	
   	// Scan for next JPEG marker

    int32 c;

    do
    	{
    	
		// skip any non-FF bytes
		
		do 
			{ 
	    	c = GetJpegChar ();
			}
		while (c != 0xFF);
		
		// skip any duplicate FFs
		
		do
			{
			c = GetJpegChar ();
			}
		while (c == 0xFF);
		
    	}
    while (c == 0);		// repeat if it was a stuffed FF/00
    
    // Verify correct restart code.

    if (c != (M_RST0 + info.nextRestartNum))
    	{
		ThrowBadFormat ();
    	}

    // Update restart state.

    info.restartRowsToGo = info.restartInRows;
    info.nextRestartNum  = (info.nextRestartNum + 1) & 7;

	fDataPosition = fStream->Position ();

	}

/*****************************************************************************/

/*
 *--------------------------------------------------------------
 *
 * QuickPredict --
 *
 *      Calculate the predictor for sample curRowBuf[col][curComp].
 *	It does not handle the special cases at image edges, such 
 *      as first row and first column of a scan. We put the special 
 *	case checkings outside so that the computations in main
 *	loop can be simpler. This has enhenced the performance
 *	significantly.
 *
 * Results:
 *      predictor is passed out.
 *
 * Side effects:
 *      None.
 *
 *--------------------------------------------------------------
 */
 
inline int32 dng_lossless_decoder::QuickPredict (int32 col,
						 				         int32 curComp,
						 				         MCU *curRowBuf,
						 				         MCU *prevRowBuf)
	{
	
    int32 diag  = prevRowBuf [col - 1] [curComp];
    int32 upper = prevRowBuf [col    ] [curComp];
    int32 left  = curRowBuf  [col - 1] [curComp];

    switch (info.Ss)
    	{
    	
		case 0:
			return 0;
			
		case 1:
			return left;

		case 2:
			return upper;

		case 3:
			return diag;

		case 4:
			return left + upper - diag;

		case 5:
			return left + ((upper - diag) >> 1);

		case 6:
       		return upper + ((left - diag) >> 1);

		case 7:
            return (left + upper) >> 1;

		default:
			{
			ThrowBadFormat ();
            return 0;
            }
              
     	}
     
	}
	
/*****************************************************************************/

/*
 *--------------------------------------------------------------
 *
 * FillBitBuffer --
 *
 *	Load up the bit buffer with at least nbits
 *	Process any stuffed bytes at this time.
 *
 * Results:
 *	None
 *
 * Side effects:
 *	The bitwise global variables are updated.
 *
 *--------------------------------------------------------------
 */

inline void dng_lossless_decoder::FillBitBuffer (int32 nbits)
	{
	
	const int32 kMinGetBits = sizeof (uint32) * 8 - 7;
	
	#if qSupportHasselblad_3FR
	
	if (fHasselblad3FR)
		{
		
		while (bitsLeft < kMinGetBits)
			{
			
			int32 c0 = GetJpegChar ();
			int32 c1 = GetJpegChar ();
			int32 c2 = GetJpegChar ();
			int32 c3 = GetJpegChar ();
			
			getBuffer = (getBuffer << 8) | c3;
			getBuffer = (getBuffer << 8) | c2;
			getBuffer = (getBuffer << 8) | c1;
			getBuffer = (getBuffer << 8) | c0;
			
			bitsLeft += 32;
			
			}
			
		return;
		
		}
	
	#endif

	if (fData)
		{

		// The byte loop below on the memory block itself: the same bytes,
		// stuffed-zero and marker handling, end-of-data error and final
		// position.

		uint64 position = fDataPosition;

		// The common case in one step: the next four bytes hold no 0xFF, so
		// the whole bytes still needed (one to four, as bitsLeft is not
		// negative; a corrupt stream can drive it below zero) append as they
		// are.

		if (bitsLeft >= 0 && bitsLeft < kMinGetBits && position + 4 <= fDataLength)
			{

			const uint8 *next = fData + position;

			const uint32 word = ((uint32) next [0] << 24) |
								((uint32) next [1] << 16) |
								((uint32) next [2] <<  8) |
								((uint32) next [3]      );

			// A zero byte of ~word is a 0xFF byte of word.

			const uint32 inverted = ~word;

			if (((inverted - 0x01010101u) & ~inverted & 0x80808080u) == 0)
				{

				const int32 needed = (kMinGetBits - bitsLeft + 7) >> 3;

				getBuffer = (getBuffer << (needed * 8)) | (word >> (32 - needed * 8));

				fDataPosition = position + (uint64) needed;

				bitsLeft += needed * 8;

				return;

				}

			}

		while (bitsLeft < kMinGetBits)
			{

			// The whole bytes still needed, when none is 0xFF: no stuffed
			// zero or marker among them, so they append as they are.

			const int32 needed = (kMinGetBits - bitsLeft + 7) >> 3;

			if (position + (uint64) needed <= fDataLength)
				{

				bool plain = true;

				for (int32 k = 0; k < needed; k++)
					{
					plain = plain && fData [position + k] != 0xFF;
					}

				if (plain)
					{

					for (int32 k = 0; k < needed; k++)
						{
						getBuffer = (getBuffer << 8) | fData [position + k];
						}

					position += (uint64) needed;

					bitsLeft += needed * 8;

					break;

					}

				}

			if (position >= fDataLength)
				{
				ThrowEndOfFile ();
				}

			int32 c = fData [position];

			if (c == 0xFF)
				{

				if (position + 1 >= fDataLength)
					{
					ThrowEndOfFile ();
					}

				if (fData [position + 1] != 0)
					{

					// A marker: the stream stays on it.

					if (bitsLeft >= nbits)
						break;

					c = 0;

					}

				else
					{
					position += 2;
					}

				}

			else
				{
				position += 1;
				}

			getBuffer = (getBuffer << 8) | c;

			bitsLeft += 8;

			}

		fDataPosition = position;

		return;

		}

    while (bitsLeft < kMinGetBits)
    	{
    	
		int32 c = GetJpegChar ();

		// If it's 0xFF, check and discard stuffed zero byte

		if (c == 0xFF)
			{
			
			int32 c2 = GetJpegChar ();
			
	    	if (c2 != 0)
	    		{

				// Oops, it's actually a marker indicating end of
				// compressed data.  Better put it back for use later.

				UnGetJpegChar ();
				UnGetJpegChar ();

				// There should be enough bits still left in the data
				// segment; if so, just break out of the while loop.

				if (bitsLeft >= nbits)
				    break;

				// Uh-oh.  Corrupted data: stuff zeroes into the data
				// stream, since this sometimes occurs when we are on the
				// last show_bits8 during decoding of the Huffman
				// segment.

				c = 0;
				
	    		}
	    		
			}
			
		getBuffer = (getBuffer << 8) | c;
		
		bitsLeft += 8;
		
   		}
 
	}

/*****************************************************************************/

inline int32 dng_lossless_decoder::show_bits8 ()
	{
	
	if (bitsLeft < 8)
		FillBitBuffer (8);
		
	return (int32) ((getBuffer >> (bitsLeft - 8)) & 0xff);
	
	}

/*****************************************************************************/

inline void dng_lossless_decoder::flush_bits (int32 nbits)
	{
	
	bitsLeft -= nbits;
	
	}

/*****************************************************************************/

inline int32 dng_lossless_decoder::get_bits (int32 nbits)
	{
	
	if (nbits > 16)
		{
		ThrowBadFormat ();
		}
	
	if (bitsLeft < nbits)
		FillBitBuffer (nbits);
		
	return (int32) ((getBuffer >> (bitsLeft -= nbits)) & (0x0FFFF >> (16 - nbits)));
	
	}

/*****************************************************************************/

inline int32 dng_lossless_decoder::get_bit ()
	{
	
	if (!bitsLeft)
		FillBitBuffer (1);
		
	return (int32) ((getBuffer >> (--bitsLeft)) & 1);
	
	}

/*****************************************************************************/

/*
 *--------------------------------------------------------------
 *
 * HuffDecode --
 *
 *	Taken from Figure F.16: extract next coded symbol from
 *	input stream.  This should becode a macro.
 *
 * Results:
 *	Next coded symbol
 *
 * Side effects:
 *	Bitstream is parsed.
 *
 *--------------------------------------------------------------
 */
 
inline int32 dng_lossless_decoder::HuffDecode (HuffmanTable *htbl)
	{
	
    // If the huffman code is less than 8 bits, we can use the fast
    // table lookup to get its value.  It's more than 8 bits about
    // 3-4% of the time.

    int32 code = show_bits8 ();
    
    if (htbl->numbits [code])
    	{
    	
		flush_bits (htbl->numbits [code]);
		
		return htbl->value [code];
		
    	}
    	
    else
    	{
    	
		flush_bits (8);
		
		int32 l = 8;
		
		while (code > htbl->maxcode [l]) 
			{
	    	code = (code << 1) | get_bit ();
	    	l++;
			}

		// With garbage input we may reach the sentinel value l = 17.

		if (l > 16) 
			{
	    	return 0;		// fake a zero as the safest result
			}
		else
			{
	    	return htbl->huffval [htbl->valptr [l] +
	    						  ((int32) (code - htbl->mincode [l]))];
			}
			
   		}
   		
	}

/*****************************************************************************/

/*
 *--------------------------------------------------------------
 *
 * HuffExtend --
 *
 *	Code and table for Figure F.12: extend sign bit
 *
 * Results:
 *	The extended value.
 *
 * Side effects:
 *	None.
 *
 *--------------------------------------------------------------
 */

inline void dng_lossless_decoder::HuffExtend (int32 &x, int32 s)
	{
	
	if (x < (0x08000 >> (16 - s)))
		{
		x += (-1 << s) + 1;
		}

	}

/*****************************************************************************/

// Section F.2.2.1: the next difference, with the bit reader in exactly the
// states the bit-by-bit decode (DecodeDifferenceBitwise) leaves it in: the same
// refills at the same points, so the same bytes read and the same errors. The
// refill below is the one show_bits8 makes. A code and its difference bits
// already buffered are then one lookup: the bit-by-bit decode would read no
// byte for them. Otherwise the bit-by-bit decode runs from this same state.

inline int32 dng_lossless_decoder::DecodeDifference (HuffmanTable *htbl)
	{

	if (bitsLeft < 8)
		FillBitBuffer (8);

	// The next kDifferenceLookupBits bits; past the buffered ones zero, which
	// no entry of a length within bitsLeft depends on.

	const uint32 index = (uint32) (bitsLeft >= kDifferenceLookupBits
								   ? getBuffer >> (bitsLeft - kDifferenceLookupBits)
								   : getBuffer << (kDifferenceLookupBits - bitsLeft)) &
						 ((1u << kDifferenceLookupBits) - 1);

	const int32 length = htbl->differenceLength [index];

	if (length && length <= bitsLeft)
		{
		bitsLeft -= length;
		return htbl->differenceValue [index];
		}

	return DecodeDifferenceBitwise (htbl);

	}

/*****************************************************************************/

int32 dng_lossless_decoder::DecodeDifferenceBitwise (HuffmanTable *htbl)
	{

	int32 d = 0;

	int32 s = HuffDecode (htbl);

	if (s)
		{

		if (s == 16 && !fBug16)
			{
			d = -32768;
			}

		else
			{
			d = get_bits (s);
			HuffExtend (d, s);
			}

		}

	return d;

	}

/*****************************************************************************/

// Called from DecodeImage () to write one row.
 
void dng_lossless_decoder::PmPutRow (MCU *buf,
								     int32 numComp,
								     int32 numCol,
								     int32 /* row */)
	{
	
	uint16 *sPtr = &buf [0] [0];
	
	uint32 pixels = numCol * numComp;
	
	fSpooler->Spool (sPtr, pixels * (uint32) sizeof (uint16));
		
	}

/*****************************************************************************/

/*
 *--------------------------------------------------------------
 *
 * DecodeFirstRow --
 *
 *	Decode the first raster line of samples at the start of 
 *      the scan and at the beginning of each restart interval.
 *	This includes modifying the component value so the real
 *      value, not the difference is returned.
 *
 * Results:
 *	None.
 *
 * Side effects:
 *	Bitstream is parsed.
 *
 *--------------------------------------------------------------
 */
 
void dng_lossless_decoder::DecodeFirstRow (MCU *curRowBuf)
	{
	
    int32 compsInScan = info.compsInScan;
    
    // Process the first column in the row.

    for (int32 curComp = 0; curComp < compsInScan; curComp++) 
    	{
    	
        int32 ci = info.MCUmembership [curComp];
        
        JpegComponentInfo *compptr = info.curCompInfo [ci];
        
        HuffmanTable *dctbl = info.dcHuffTblPtrs [compptr->dcTblNo];

        // Section F.2.2.1: decode the difference

  		int32 d = DecodeDifference (dctbl);

		// Add the predictor to the difference.

	    int32 Pr = info.dataPrecision;
	    int32 Pt = info.Pt;
    
        curRowBuf [0] [curComp] = (ComponentType) (d + (1 << (Pr-Pt-1)));
        
    	}
    	
    // Process the rest of the row.
    
    int32 numCOL = info.imageWidth;
    
    for (int32 col = 1; col < numCOL; col++)
    	{

        for (int32 curComp = 0; curComp < compsInScan; curComp++)
        	{
        	
            int32 ci = info.MCUmembership [curComp];
            
            JpegComponentInfo *compptr = info.curCompInfo [ci];
            
            HuffmanTable *dctbl = info.dcHuffTblPtrs [compptr->dcTblNo];

			// Section F.2.2.1: decode the difference

	  		int32 d = DecodeDifference (dctbl);
	            
			// Add the predictor to the difference.

            curRowBuf [col] [curComp] = (ComponentType) (d + curRowBuf [col-1] [curComp]);
            
       		}
       		
    	}
    	
    // Update the restart counter

    if (info.restartInRows)
    	{
       	info.restartRowsToGo--;
    	}
    	
	}

/*****************************************************************************/

/*
 *--------------------------------------------------------------
 *
 * DecodeImage --
 *
 *      Decode the input stream. This includes modifying
 *      the component value so the real value, not the
 *      difference is returned.
 *
 * Results:
 *      None.
 *
 * Side effects:
 *      Bitstream is parsed.
 *
 *--------------------------------------------------------------
 */
 
void dng_lossless_decoder::DecodeImage ()
	{
	
	#define swap(type,a,b) {type c; c=(a); (a)=(b); (b)=c;}

    int32 numCOL      = info.imageWidth;
    int32 numROW	  = info.imageHeight;
    int32 compsInScan = info.compsInScan;
    
    // Precompute the decoding table for each table.
    
    HuffmanTable *ht [4];

	memset (ht, 0, sizeof (ht));
    
	for (int32 curComp = 0; curComp < compsInScan; curComp++)
    	{
    	
        int32 ci = info.MCUmembership [curComp];
        
        JpegComponentInfo *compptr = info.curCompInfo [ci];
        
        ht [curComp] = info.dcHuffTblPtrs [compptr->dcTblNo];

   		}
		
	MCU *prevRowBuf = mcuROW1;
	MCU *curRowBuf  = mcuROW2;
	
	#if qSupportCanon_sRAW
		
	// Canon sRAW support
	
	if (info.compInfo [0].hSampFactor == 2 &&
		info.compInfo [0].vSampFactor == 1)
		{
	
		for (int32 row = 0; row < numROW; row++)
			{
			
			// Initialize predictors.
			
			int32 p0;
			int32 p1;
			int32 p2;
			
			if (row == 0)
				{
				p0 = 1 << 14;
				p1 = 1 << 14;
				p2 = 1 << 14;
				}
				
			else
				{
				p0 = prevRowBuf [0] [0];
				p1 = prevRowBuf [0] [1];
				p2 = prevRowBuf [0] [2];
				}
			
			for (int32 col = 0; col < numCOL; col += 2)
				{
				
				// Read first luminance component.
				
					{
				
					int32 d = 0;
				
					int32 s = HuffDecode (ht [0]);
					
					if (s)
						{

						if (s == 16)
							{
							d = -32768;
							}
						
						else
							{
							d = get_bits (s);
							HuffExtend (d, s);
							}

						}
						
					p0 += d;
					
					curRowBuf [col] [0] = (ComponentType) p0;
				
					}
				
				// Read second luminance component.
				
					{
				
					int32 d = 0;
				
					int32 s = HuffDecode (ht [0]);
					
					if (s)
						{

						if (s == 16)
							{
							d = -32768;
							}
						
						else
							{
							d = get_bits (s);
							HuffExtend (d, s);
							}

						}
						
					p0 += d;
					
					curRowBuf [col + 1] [0] = (ComponentType) p0;
				
					}
				
				// Read first chroma component.
				
					{
				
					int32 d = 0;
				
					int32 s = HuffDecode (ht [1]);
					
					if (s)
						{

						if (s == 16)
							{
							d = -32768;
							}
						
						else
							{
							d = get_bits (s);
							HuffExtend (d, s);
							}

						}
						
					p1 += d;
					
					curRowBuf [col    ] [1] = (ComponentType) p1;
					curRowBuf [col + 1] [1] = (ComponentType) p1;
				
					}
				
				// Read second chroma component.
				
					{
				
					int32 d = 0;
				
					int32 s = HuffDecode (ht [2]);
					
					if (s)
						{

						if (s == 16)
							{
							d = -32768;
							}
						
						else
							{
							d = get_bits (s);
							HuffExtend (d, s);
							}

						}
						
					p2 += d;
					
					curRowBuf [col    ] [2] = (ComponentType) p2;
					curRowBuf [col + 1] [2] = (ComponentType) p2;
				
					}
								
				}
			
			PmPutRow (curRowBuf, compsInScan, numCOL, row);

			swap (MCU *, prevRowBuf, curRowBuf);
			
			}
			
		return;
		
		}
		
	if (info.compInfo [0].hSampFactor == 2 &&
		info.compInfo [0].vSampFactor == 2)
		{
	
		for (int32 row = 0; row < numROW; row += 2)
			{
			
			// Initialize predictors.
			
			int32 p0;
			int32 p1;
			int32 p2;
			
			if (row == 0)
				{
				p0 = 1 << 14;
				p1 = 1 << 14;
				p2 = 1 << 14;
				}
				
			else
				{
				p0 = prevRowBuf [0] [0];
				p1 = prevRowBuf [0] [1];
				p2 = prevRowBuf [0] [2];
				}
			
			for (int32 col = 0; col < numCOL; col += 2)
				{
				
				// Read first luminance component.
				
					{
				
					int32 d = 0;
				
					int32 s = HuffDecode (ht [0]);
					
					if (s)
						{

						if (s == 16)
							{
							d = -32768;
							}
						
						else
							{
							d = get_bits (s);
							HuffExtend (d, s);
							}

						}
						
					p0 += d;
					
					prevRowBuf [col] [0] = (ComponentType) p0;
				
					}
				
				// Read second luminance component.
				
					{
				
					int32 d = 0;
				
					int32 s = HuffDecode (ht [0]);
					
					if (s)
						{

						if (s == 16)
							{
							d = -32768;
							}
						
						else
							{
							d = get_bits (s);
							HuffExtend (d, s);
							}

						}
						
					p0 += d;
					
					prevRowBuf [col + 1] [0] = (ComponentType) p0;
				
					}
				
				// Read third luminance component.
				
					{
				
					int32 d = 0;
				
					int32 s = HuffDecode (ht [0]);
					
					if (s)
						{

						if (s == 16)
							{
							d = -32768;
							}
						
						else
							{
							d = get_bits (s);
							HuffExtend (d, s);
							}

						}
						
					p0 += d;
					
					curRowBuf [col] [0] = (ComponentType) p0;
				
					}
				
				// Read fourth luminance component.
				
					{
				
					int32 d = 0;
				
					int32 s = HuffDecode (ht [0]);
					
					if (s)
						{

						if (s == 16)
							{
							d = -32768;
							}
						
						else
							{
							d = get_bits (s);
							HuffExtend (d, s);
							}

						}
						
					p0 += d;
					
					curRowBuf [col + 1] [0] = (ComponentType) p0;
				
					}
				
				// Read first chroma component.
				
					{
				
					int32 d = 0;
				
					int32 s = HuffDecode (ht [1]);
					
					if (s)
						{

						if (s == 16)
							{
							d = -32768;
							}
						
						else
							{
							d = get_bits (s);
							HuffExtend (d, s);
							}

						}
						
					p1 += d;
					
					prevRowBuf [col    ] [1] = (ComponentType) p1;
					prevRowBuf [col + 1] [1] = (ComponentType) p1;

					curRowBuf [col    ] [1] = (ComponentType) p1;
					curRowBuf [col + 1] [1] = (ComponentType) p1;
				
					}
				
				// Read second chroma component.
				
					{
				
					int32 d = 0;
				
					int32 s = HuffDecode (ht [2]);
					
					if (s)
						{

						if (s == 16)
							{
							d = -32768;
							}
						
						else
							{
							d = get_bits (s);
							HuffExtend (d, s);
							}

						}
						
					p2 += d;
					
					prevRowBuf [col    ] [2] = (ComponentType) p2;
					prevRowBuf [col + 1] [2] = (ComponentType) p2;
				
					curRowBuf [col    ] [2] = (ComponentType) p2;
					curRowBuf [col + 1] [2] = (ComponentType) p2;
				
					}
								
				}
			
			PmPutRow (prevRowBuf, compsInScan, numCOL, row);
			PmPutRow (curRowBuf, compsInScan, numCOL, row);

			}
			
		return;
		
		}

	#endif
	
	#if qSupportHasselblad_3FR
	
	if (info.Ss == 8)
		{
		
		fHasselblad3FR = true;
		
		for (int32 row = 0; row < numROW; row++)
			{
			
			int32 p0 = 32768;
			int32 p1 = 32768;
			
			for (int32 col = 0; col < numCOL; col += 2)
				{
				
				int32 s0 = HuffDecode (ht [0]);
				int32 s1 = HuffDecode (ht [0]);
				
				if (s0)
					{
					int32 d = get_bits (s0);
					if (s0 == 16)
						{
						d = -32768;
						}
					else
						{
						HuffExtend (d, s0);
						}
					p0 += d;
					}

				if (s1)
					{
					int32 d = get_bits (s1);
					if (s1 == 16)
						{
						d = -32768;
						}
					else
						{
						HuffExtend (d, s1);
						}
					p1 += d;
					}

				curRowBuf [col    ] [0] = (ComponentType) p0;
				curRowBuf [col + 1] [0] = (ComponentType) p1;
				
				}
			
			PmPutRow (curRowBuf, compsInScan, numCOL, row);

			}

		return;
		
		}
	
	#endif
	
    // Decode the first row of image. Output the row and
    // turn this row into a previous row for later predictor
    // calculation.

    DecodeFirstRow (mcuROW1);
    
    PmPutRow (mcuROW1, compsInScan, numCOL, 0);
    
	// Process each row.

    for (int32 row = 1; row < numROW; row++)
    	{

        // Account for restart interval, process restart marker if needed.

		if (info.restartInRows)
			{
			
			if (info.restartRowsToGo == 0)
				{
				
				ProcessRestart ();
            
                // Reset predictors at restart.
                
				DecodeFirstRow (curRowBuf);
				
				PmPutRow (curRowBuf, compsInScan, numCOL, row);
				
				swap (MCU *, prevRowBuf, curRowBuf);
				
				continue;
				
           		}
           		
			info.restartRowsToGo--;
           
			}
			
		// The upper neighbors are predictors for the first column.

        for (int32 curComp = 0; curComp < compsInScan; curComp++)
        	{
        	
	        // Section F.2.2.1: decode the difference

	  		int32 d = DecodeDifference (ht [curComp]);
	            
	        // First column of row above is predictor for first column.

            curRowBuf [0] [curComp] = (ComponentType) (d + prevRowBuf [0] [curComp]);
            
			}

        // For the rest of the column on this row, predictor
        // calculations are based on PSV. 

     	if (compsInScan == 2 && info.Ss == 1)
    		{
    		
    		// This is the combination used by both the Canon and Kodak raw formats. 
    		// Unrolling the general case logic results in a significant speed increase.
    		
    		uint16 *dPtr = &curRowBuf [1] [0];
    		
    		int32 prev0 = dPtr [-2];
    		int32 prev1 = dPtr [-1];
    		
			for (int32 col = 1; col < numCOL; col++)
	        	{
	        	
		        prev0 += DecodeDifference (ht [0]);

		        prev1 += DecodeDifference (ht [1]);

				dPtr [0] = (uint16) prev0;
				dPtr [1] = (uint16) prev1;
				
				dPtr += 2;
				
       			}
       			
       		}
       		
       	else
       		{
       		
			for (int32 col = 1; col < numCOL; col++)
	        	{
	        	
	            for (int32 curComp = 0; curComp < compsInScan; curComp++)
	            	{
	            	
		 	        // Section F.2.2.1: decode the difference

			  		int32 d = DecodeDifference (ht [curComp]);
			            
			        // Predict the pixel value.
		            
	                int32 predictor = QuickPredict (col,
		                						    curComp,
		                						    curRowBuf,
		                						    prevRowBuf);
		                						  
	                // Save the difference.

	                curRowBuf [col] [curComp] = (ComponentType) (d + predictor);
	                
					}
					
				}

        	}

		PmPutRow (curRowBuf, compsInScan, numCOL, row);
		
		swap (MCU *, prevRowBuf, curRowBuf);
		
    	}
    	
    #undef swap
	
	}

/*****************************************************************************/

// Parallel decode of one large scan (DecodeImageParallel).
//
// In a scan with one Huffman table for every component, predictor 1 and no
// restart intervals, the bits are one run of symbols (a code and its
// difference bits), and decoding a symbol is a function of its bit position
// alone. A decode started at a wrong position falls onto the symbol starts of
// the right one within a few symbols (Huffman codes resynchronize). So the
// unstuffed scan bits are cut into chunks that decode at the same time, each
// from its first bit. One pass in chunk order then joins each chunk to the
// true symbol path: it decodes the true path from the end of the chunks
// before until it meets a symbol start of the chunk's own decode, from where
// that decode is the true one. The differences then add up down the first
// column and along each row, as in DecodeImage, in bands of rows that go to
// the spooler from several threads at once.
//
// The differences of only a few chunks per thread are in memory at once, in
// slots used again: a thread takes the next chunks when a slot is free; the
// thread that finishes the next chunks in order joins them and plans the
// rows they complete, whose bands any thread then sends to the spooler; once
// those rows are sent, the chunks' slots are free (the symbols of a row not
// yet complete are copied over to the next rows planned). So the memory stays
// a few chunks' worth, whatever the scan size, with no wait between groups
// of chunks.
//
// The bits are the ones DecodeImage reads: the scan bytes with the stuffed
// zero after each 0xFF removed, up to the first marker, then zero bits. They
// are unstuffed in place, piece by piece: each piece's bytes move to the
// start of its own stuffed bytes, so the stream's memory holds the bits in
// pieces with a few bytes of gap between them. A scan that ends without a
// marker is decoded by DecodeImage: there the point where the read runs out
// of data (and throws) depends on its refills.

// Stuffed scan bytes per piece; one chunk decodes one piece.

static const uint32 kParallelChunkBytes = 1 << 17;

// Smaller scans (one tile of a tiled image) are decoded by DecodeImage: the
// tiles of an image already decode on several threads, and a few chunks do
// not pay for the thread start and the join pass.

static const uint64 kParallelMinimumScanBytes = 1 << 22;

// Symbol starts each chunk keeps for the join pass. The true path meets a
// chunk's decode within a few symbols; past the kept starts the join pass
// decodes the rest of the chunk itself.

static const uint32 kParallelJoinStarts = 1024;

// Chunks one thread decodes in turn, symbol by symbol.

static const uint32 kParallelInterleavedChunks = 4;

// Items (of kParallelInterleavedChunks chunks) per thread whose differences
// are in memory at once: an item waits for a free slot until the rows of an
// item that many before it went to the spooler.

static const uint32 kParallelSlotItemsPerThread = 2;

// Scan rows per band of the output, at least.

static const uint32 kParallelBandRows = 16;

// Out of line: inlined into the chunk loop, a rare path takes the registers
// the loop's decodes need.

#if defined(_MSC_VER) && !defined(__clang__)
#define DNG_LOSSLESS_NOINLINE __declspec(noinline)
#else
#define DNG_LOSSLESS_NOINLINE __attribute__((noinline))
#endif

/*****************************************************************************/

// Eight bytes from p as one big-endian word.

static inline uint64 ReadBigEndian64 (const uint8 *p)
	{

	uint64 word;

	memcpy (&word, p, sizeof (word));

	#if qDNGBigEndian

	return word;

	#elif defined(_MSC_VER) && !defined(__clang__)

	return _byteswap_uint64 (word);

	#else

	return __builtin_bswap64 (word);

	#endif

	}

/*****************************************************************************/

// The unstuffed scan as the parallel decode reads it: its bytes lie in
// pieces in memory (each piece at the start of its stuffed bytes), in scan
// order; past the last byte the bits are zero.

struct ScanPiece
	{

	// The piece's first unstuffed byte in the scan, where it lies in memory,
	// and its byte count (at least 1).

	uint64 logical;
	uint64 physical;
	uint64 length;

	};

class ScanBits
	{

	public:

		const uint8 *fData;

		uint64 fSize;

		std::vector<ScanPiece> fPieces;

		ScanBits ()

			:	fData (NULL)
			,	fSize (0)
			,	fPieces ()

			{
			}

		// The piece holding scan byte "byte" (below fSize).

		const ScanPiece & Find (uint64 byte) const
			{

			const std::vector<ScanPiece>::const_iterator next =
				std::upper_bound (fPieces.begin (),
								  fPieces.end (),
								  byte,
								  [] (uint64 value, const ScanPiece &piece)
									  {
									  return value < piece.logical;
									  });

			return *(next - 1);

			}

		uint8 Byte (uint64 byte) const
			{

			if (byte >= fSize)
				{
				return 0;
				}

			const ScanPiece &piece = Find (byte);

			return fData [piece.physical + (byte - piece.logical)];

			}

		// The 64 scan bits from bit position "bit" on, most significant
		// first.

		uint64 Peek (uint64 bit) const
			{

			const uint64 byte = bit >> 3;

			uint64 word = 0;

			if (byte < fSize)
				{

				const ScanPiece &piece = Find (byte);

				if (byte + 8 <= piece.logical + piece.length)
					{
					word = ReadBigEndian64 (fData + piece.physical + (byte - piece.logical));
					}

				else
					{

					for (uint32 k = 0; k < 8; k++)
						{
						word = (word << 8) | Byte (byte + k);
						}

					}

				}

			return word << (bit & 7);

			}

	};

/*****************************************************************************/

// The piece holding scan byte "byte", or for a byte past the scan an empty
// piece there. Out of line, by value: the chunk loop's readers stay in
// registers.

static DNG_LOSSLESS_NOINLINE ScanPiece FindScanPiece (const ScanBits &bits,
													  uint64 byte)
	{

	if (byte < bits.fSize)
		{
		return bits.Find (byte);
		}

	ScanPiece none;

	none.logical  = byte;
	none.physical = 0;
	none.length   = 0;

	return none;

	}

static DNG_LOSSLESS_NOINLINE uint64 PeekScanBitsAcrossPieces (const ScanBits &bits,
															  uint64 bit)
	{
	return bits.Peek (bit);
	}

/*****************************************************************************/

// The scan bits from a bit position on, read ahead into a word: the symbol
// decode then shifts the word instead of reading memory per symbol. The
// reader keeps the piece it is in, so a refill inside a piece is one load.

class ScanBitReader
	{

	private:

		const ScanBits *fBits;

		// The reader's piece: the address of scan byte n is fBase + n for n
		// below fPieceEnd (none past the scan).

		uintptr_t fBase;
		uint64 fPieceEnd;

		uint64 fNextByte;

	public:

		// The bits from the reader's position on, most significant first;
		// fAvailable of them valid.

		uint64 fBuffer;
		uint32 fAvailable;

		ScanBitReader (const ScanBits &bits,
					   uint64 bit)

			:	fBits (&bits)
			,	fBase (0)
			,	fPieceEnd (0)
			,	fNextByte (bit >> 3)
			,	fBuffer (0)
			,	fAvailable (0)

			{

			Refill ();

			Consume ((uint32) (bit & 7));

			}

		uint64 Position () const
			{
			return fNextByte * 8 - fAvailable;
			}

		// At least 56 valid bits. The whole next word is or'ed in: its bits
		// past the counted bytes are the stream's own, so the next refill
		// or's in the same values.

		void Refill ()
			{

			uint64 word;

			if (fNextByte + 8 <= fPieceEnd)
				{
				word = ReadBigEndian64 ((const uint8 *) (fBase + (uintptr_t) fNextByte));
				}

			else
				{

				// Into the piece holding the next byte; a word across two
				// pieces (or the scan's end) byte by byte.

				const ScanPiece piece = FindScanPiece (*fBits, fNextByte);

				fBase     = (uintptr_t) (fBits->fData + piece.physical) - (uintptr_t) piece.logical;
				fPieceEnd = piece.logical + piece.length;

				word = (fNextByte + 8 <= fPieceEnd)
					 ? ReadBigEndian64 ((const uint8 *) (fBase + (uintptr_t) fNextByte))
					 : PeekScanBitsAcrossPieces (*fBits, fNextByte * 8);

				}

			fBuffer |= word >> fAvailable;

			const uint32 bytes = (63 - fAvailable) >> 3;

			fNextByte += bytes;

			fAvailable += bytes * 8;

			}

		void Consume (uint32 bits)
			{
			fBuffer <<= bits;
			fAvailable -= bits;
			}

	};

// The most bits one symbol takes: a code of 17 bits (HuffDecode's limit)
// and 16 difference bits.

static const uint32 kLongestScanSymbol = 33;

/*****************************************************************************/

// The s difference bits after a code of "length" bits at the head of "bits"
// (none for s = 0), HuffExtend'ed; and the bits code and difference take.
// Without branches, as the sign of a difference does not predict.

static inline uint32 ExtendScanDifference (uint64 bits,
										   int32 length,
										   int32 s,
										   uint16 &difference)
	{

	const int32 raw = (int32) (((bits << length) >> 1) >> (63 - s));

	const int32 half = (1 << s) >> 1;

	const int32 negative = -(int32) (raw < half);

	difference = (uint16) (raw + (negative & (1 - (1 << s))));

	return (uint32) (length + s);

	}

// One symbol at the head of "bits" (at least 33 valid bits): the difference
// DecodeDifferenceBitwise returns for it, and the bits it takes. The table's
// values are at most 16.

static inline uint32 DecodeScanSymbol (const HuffmanTable *table,
									   bool bug16,
									   uint64 bits,
									   uint16 &difference)
	{

	const uint32 head = (uint32) (bits >> 56);

	int32 length = table->numbits [head];

	int32 s;

	if (length)
		{
		s = table->value [head];
		}

	else
		{

		// HuffDecode's bit-by-bit path; past 16 bits (l = 17) it fakes a
		// zero.

		int32 code = (int32) head;

		int32 l = 8;

		while (code > table->maxcode [l])
			{
			code = (code << 1) | (int32) ((bits >> (63 - l)) & 1);
			l++;
			}

		if (l > 16)
			{
			s = 0;
			}

		else
			{
			s = table->huffval [table->valptr [l] + (code - table->mincode [l])];
			}

		length = l;

		}

	if (s == 16 && !bug16)
		{
		difference = (uint16) -32768;
		return (uint32) length;
		}

	return ExtendScanDifference (bits, length, s, difference);

	}

/*****************************************************************************/

// The codes of at most 8 bits, by the first 8 stream bits: code bits << 8 |
// difference bits. 0 for the rest (longer codes, and 16 without the bug16
// difference bits), which DecodeScanSymbol decodes.

struct ScanDecodeTable
	{

	uint16 packed [256];

	const HuffmanTable *table;

	bool bug16;

	ScanDecodeTable (const HuffmanTable *huffmanTable,
					 bool bug16Data)

		:	table (huffmanTable)
		,	bug16 (bug16Data)

		{

		for (uint32 head = 0; head < 256; head++)
			{

			const int32 length = table->numbits [head];

			const int32 s = table->value [head];

			packed [head] = (length == 0 || (s == 16 && !bug16))
						  ? 0
						  : (uint16) ((length << 8) | s);

			}

		}

	};

// DecodeScanSymbol out of line: inlined into the chunk loop, its bit-by-bit
// path takes the registers the loop's two decodes need.

static DNG_LOSSLESS_NOINLINE uint32 DecodeScanSymbolOutOfLine (const ScanDecodeTable &decodeTable,
															   uint64 bits,
															   uint16 &difference)
	{
	return DecodeScanSymbol (decodeTable.table, decodeTable.bug16, bits, difference);
	}

// DecodeScanSymbol, with one table load for a code of at most 8 bits.

static inline uint32 DecodeScanSymbolFast (const ScanDecodeTable &decodeTable,
										   uint64 bits,
										   uint16 &difference)
	{

	const uint32 entry = decodeTable.packed [bits >> 56];

	if (entry == 0)
		{
		return DecodeScanSymbolOutOfLine (decodeTable, bits, difference);
		}

	return ExtendScanDifference (bits, (int32) (entry >> 8), (int32) (entry & 0xFF), difference);

	}

/*****************************************************************************/

namespace
	{

	struct StuffedPiece
		{

		uint64 begin;
		uint64 end;

		// The stuffed zeros in [begin, end) before the first marker, and the
		// position of a marker that starts in [begin, end) (0 for none).

		uint64 stuffedZeros;
		uint64 marker;

		// The byte before the piece is a 0xFF, whose stuffed zero is the
		// piece's first byte (read before the unstuffing overwrites it).

		bool stuffedFirst;

		uint64 output;

		};

	struct ParallelScanChunk
		{

		// Symbols that start before endBit, from firstBit on.

		uint64 firstBit;
		uint64 endBit;

		// The decode from firstBit: its differences, the bit after its last
		// symbol, and its first symbol starts.

		uint16 *differences;
		uint64 capacity;
		uint64 symbolCount;
		uint64 exitBit;

		uint32 startCount;
		uint64 starts [kParallelJoinStarts];

		// The join pass: true-path symbols before the decode is met (lead),
		// the first true symbol of the decode (joinIndex) and how many of its
		// symbols are taken, and true-path symbols after them up to endBit
		// when the decode stopped at its capacity (tail).

		std::vector<uint16> lead;
		uint64 joinIndex;
		uint64 joinCount;
		std::vector<uint16> tail;

		};

	// The decode of one chunk from its first bit.

	class ChunkDecode
		{

		private:

			// The chunk's fields the loop reads, held here so they stay in
			// registers.

			ParallelScanChunk &fChunk;

			const ScanDecodeTable &fDecodeTable;

			const uint64 fEndBit;
			const uint64 fCapacity;

			uint16 *const fDifferences;

			ScanBitReader fReader;

			uint64 fCount;

		public:

			ChunkDecode (ParallelScanChunk &chunk,
						 const ScanDecodeTable &decodeTable,
						 const ScanBits &bits)

				:	fChunk (chunk)
				,	fDecodeTable (decodeTable)
				,	fEndBit (chunk.endBit)
				,	fCapacity (chunk.capacity)
				,	fDifferences (chunk.differences)
				,	fReader (bits, chunk.firstBit)
				,	fCount (0)

				{
				}

			bool Active () const
				{
				return fCount < fCapacity && fReader.Position () < fEndBit;
				}

			void Step ()
				{

				if (fReader.fAvailable < kLongestScanSymbol)
					{
					fReader.Refill ();
					}

				fReader.Consume (DecodeScanSymbolFast (fDecodeTable,
													   fReader.fBuffer,
													   fDifferences [fCount]));

				fCount++;

				}

			// The first symbols, keeping their starts.

			void StepKeepingStarts ()
				{

				while (fCount < kParallelJoinStarts && Active ())
					{
					fChunk.starts [fCount] = fReader.Position ();
					Step ();
					}

				fChunk.startCount = (uint32) fCount;

				}

			// The rest of the chunk, and its results.

			void Complete ()
				{

				while (Active ())
					{
					Step ();
					}

				fChunk.symbolCount = fCount;
				fChunk.exitBit     = fReader.Position ();

				}

		};

	struct ScanSegment
		{
		const uint16 *data;
		uint64 count;
		};

	// The symbols in index order, as segments of the chunk decodes and the
	// join pass.

	class ScanSymbols
		{

		private:

			std::vector<ScanSegment> fSegments;

			std::vector<uint64> fFirst;

			uint64 fCount;

		public:

			// The symbols from index "first" on.

			explicit ScanSymbols (uint64 first = 0)
				:	fCount (first)
				{
				}

			void Append (const uint16 *data,
						 uint64 count)
				{

				if (count)
					{

					ScanSegment segment = { data, count };

					fSegments.push_back (segment);

					fFirst.push_back (fCount);

					fCount += count;

					}

				}

			// The segment holding symbol "index".

			size_t Find (uint64 index) const
				{
				return (size_t) (std::upper_bound (fFirst.begin (), fFirst.end (), index) - fFirst.begin ()) - 1;
				}

			uint16 At (uint64 index) const
				{

				const size_t segment = Find (index);

				return fSegments [segment].data [index - fFirst [segment]];

				}

			// The longest run of symbols from "index" on in one segment, up to
			// "end".

			const uint16 * Run (uint64 index,
								uint64 end,
								uint64 &count) const
				{

				const size_t segment = Find (index);

				count = Min_uint64 (end, fFirst [segment] + fSegments [segment].count) - index;

				return fSegments [segment].data + (index - fFirst [segment]);

				}

		};

	// Rows [rowsBegin, rowsEnd) for the spooler, from the symbols from
	// rowsBegin on: the ones carried over from the batch before (carry) and
	// the items' before endItem. Its bands taken and done.

	struct ParallelRowBatch
		{

		std::vector<uint16> carry;

		ScanSymbols symbols;

		uint64 rowsBegin;
		uint64 rowsEnd;

		uint32 endItem;

		uint32 bandCount;
		uint32 bandsTaken;
		uint32 bandsDone;

		};

	uint64 GreatestCommonDivisor (uint64 a,
								  uint64 b)
		{

		while (b)
			{
			const uint64 r = a % b;
			a = b;
			b = r;
			}

		return a;

		}

	// The fewest scan rows that span whole spooler rows.

	uint64 ParallelUnitRows (uint64 rowSymbols,
							 uint64 spoolRowSymbols)
		{
		return spoolRowSymbols / GreatestCommonDivisor (rowSymbols, spoolRowSymbols);
		}

	// Scan rows per band: a multiple of the unit rows, at least
	// kParallelBandRows.

	uint64 ParallelBandRows (uint64 unitRows)
		{
		return unitRows * ((kParallelBandRows + unitRows - 1) / unitRows);
		}

	}

/*****************************************************************************/

// The scan bytes [begin, end) of "data" with the stuffed zero after each 0xFF
// removed, up to the first marker: the bytes DecodeImage's bit reader takes.
// Pieces of the scan are counted, then unstuffed in place, each to the start
// of its own bytes, on the host's threads. False (and the data unchanged)
// when the data ends without a marker.

static bool UnstuffScan (dng_host &host,
						 uint8 *data,
						 uint64 begin,
						 uint64 end,
						 ScanBits &bits,
						 uint64 &markerPosition)
	{

	const uint32 pieceCount = (uint32) ((end - begin + kParallelChunkBytes - 1) / kParallelChunkBytes);

	std::vector<StuffedPiece> pieces (pieceCount);

	for (uint32 k = 0; k < pieceCount; k++)
		{
		pieces [k].begin        = begin + (uint64) k * kParallelChunkBytes;
		pieces [k].end          = Min_uint64 (end, pieces [k].begin + kParallelChunkBytes);
		pieces [k].stuffedZeros = 0;
		pieces [k].marker       = 0;
		pieces [k].stuffedFirst = false;
		pieces [k].output       = 0;
		}

	// A zero after 0xFF is stuffed; any other byte after 0xFF makes the 0xFF
	// a marker. A 0xFF at the last byte has nothing after it: no marker.

	RunParallelItems (host, pieceCount, [&] (uint32 k, uint32 /* thread */)
		{

		StuffedPiece &piece = pieces [k];

		// From the byte before the piece: its 0xFF stuffs the piece's first
		// byte.

		uint64 position = (k > 0) ? piece.begin - 1 : piece.begin;

		piece.stuffedFirst = (k > 0) && data [position] == 0xFF;

		while (position < piece.end)
			{

			const uint8 *mark = (const uint8 *) memchr (data + position, 0xFF, (size_t) (piece.end - position));

			if (!mark)
				{
				break;
				}

			position = (uint64) (mark - data);

			if (position + 1 >= end)
				{
				break;
				}

			if (data [position + 1] != 0)
				{

				if (position >= piece.begin)
					{
					piece.marker = position;
					}

				break;

				}

			if (position + 1 < piece.end)
				{
				piece.stuffedZeros++;
				}

			position += 2;

			}

		});

	// The first marker, and where each piece before it goes in the scan.

	uint64 output = 0;

	uint32 markerPiece = pieceCount;

	for (uint32 k = 0; k < pieceCount; k++)
		{

		pieces [k].output = output;

		if (pieces [k].marker)
			{
			markerPiece = k;
			markerPosition = pieces [k].marker;
			break;
			}

		output += (pieces [k].end - pieces [k].begin) - pieces [k].stuffedZeros;

		}

	if (markerPiece == pieceCount)
		{
		return false;
		}

	// Each piece in place: its bytes only move towards its start, and the
	// pieces do not overlap.

	RunParallelItems (host, markerPiece + 1, [&] (uint32 k, uint32 /* thread */)
		{

		const StuffedPiece &piece = pieces [k];

		const uint64 limit = Min_uint64 (piece.end, markerPosition);

		uint64 position = piece.begin;

		uint8 *next = data + piece.begin;

		// Before the marker every 0xFF has a stuffed zero after it.

		if (piece.stuffedFirst)
			{
			position++;
			}

		while (position < limit)
			{

			const uint8 *mark = (const uint8 *) memchr (data + position, 0xFF, (size_t) (limit - position));

			const uint64 run = mark ? (uint64) (mark - (data + position)) : limit - position;

			memmove (next, data + position, (size_t) run);

			next += run;

			position += run;

			if (!mark)
				{
				break;
				}

			*next++ = 0xFF;

			position += (position + 1 < limit) ? 2 : 1;

			}

		});

	bits.fData = data + begin;

	bits.fSize = pieces [markerPiece].output +
				 (markerPosition - pieces [markerPiece].begin) - pieces [markerPiece].stuffedZeros;

	bits.fPieces.clear ();

	for (uint32 k = 0; k <= markerPiece; k++)
		{

		const uint64 next = (k < markerPiece) ? pieces [k + 1].output : bits.fSize;

		if (next > pieces [k].output)
			{

			ScanPiece piece;

			piece.logical  = pieces [k].output;
			piece.physical = pieces [k].begin - begin;
			piece.length   = next - pieces [k].output;

			bits.fPieces.push_back (piece);

			}

		}

	return true;

	}

/*****************************************************************************/

bool dng_lossless_decoder::CanDecodeParallel (uint32 threads) const
	{

	if (!fWritableData || info.Ss != 1 || info.restartInRows != 0)
		{
		return false;
		}

	if (info.compInfo [0].hSampFactor == 2 &&
		(info.compInfo [0].vSampFactor == 1 || info.compInfo [0].vSampFactor == 2))
		{
		return false;
		}

	if (fDataLength - fDataPosition < kParallelMinimumScanBytes)
		{
		return false;
		}

	if (!fSpooler->CanSpoolRows () || fSpooler->RowBytes () == 0 || (fSpooler->RowBytes () & 1))
		{
		return false;
		}

	// Each thread holds one band: a band of more than kParallelBandRows
	// rows (a scan row width that shares little with the spooler row), or
	// bands of all threads together more than the image, cost more memory
	// than the decode by DecodeImage.

	const uint64 unitRows = ParallelUnitRows ((uint64) info.imageWidth * (uint64) info.compsInScan,
											  fSpooler->RowBytes () / sizeof (uint16));

	if (unitRows > kParallelBandRows ||
		(uint64) threads * ParallelBandRows (unitRows) > (uint64) info.imageHeight)
		{
		return false;
		}

	// One table for every component, whose values are at most 16 (the
	// difference bits of a larger one DecodeImage reads with an undefined
	// shift).

	const HuffmanTable *table = info.dcHuffTblPtrs [info.curCompInfo [0]->dcTblNo];

	for (int32 component = 1; component < info.compsInScan; component++)
		{

		if (info.dcHuffTblPtrs [info.curCompInfo [component]->dcTblNo] != table)
			{
			return false;
			}

		}

	int32 valueCount = 0;

	for (int32 l = 1; l <= 16; l++)
		{
		valueCount += table->bits [l];
		}

	for (int32 p = 0; p < valueCount && p < 256; p++)
		{

		if (table->huffval [p] > 16)
			{
			return false;
			}

		}

	return true;

	}

/*****************************************************************************/

void dng_lossless_decoder::DecodeImageParallel (dng_host &host,
												const ScanBits &bits,
												uint32 threads)
	{

	const int32 components = info.compsInScan;

	const uint64 rows         = (uint64) info.imageHeight;
	const uint64 rowSymbols   = (uint64) info.imageWidth * (uint64) components;
	const uint64 symbolTotal  = rowSymbols * rows;

	const HuffmanTable *table = info.dcHuffTblPtrs [info.curCompInfo [0]->dcTblNo];

	const bool bug16 = fBug16;

	const ScanDecodeTable decodeTable (table, bug16);

	// The fewest bits a symbol takes: no chunk holds more symbols than its
	// bits over that.

	uint32 shortestSymbol = 17;

		{

		int32 valueIndex = 0;

		for (int32 codeLength = 1; codeLength <= 16; codeLength++)
			{

			for (int32 k = 0; k < table->bits [codeLength] && valueIndex < 256; k++, valueIndex++)
				{

				const int32 differenceBits = table->huffval [valueIndex];

				const int32 extra = (differenceBits == 16 && !bug16) ? 0 : differenceBits;

				shortestSymbol = Min_uint32 (shortestSymbol, (uint32) (codeLength + extra));

				}

			}

		}

	// One chunk per piece; the chunks of a wave, and one block for their
	// differences, used again by every wave.

	const uint32 chunkTotal = (uint32) bits.fPieces.size ();

	// At least one symbol, for a block of nonzero size (a scan of no bits).

	uint64 chunkCapacity = 1;

	for (const ScanPiece &piece : bits.fPieces)
		{
		chunkCapacity = Max_uint64 (chunkCapacity,
									Min_uint64 (symbolTotal,
												(piece.length * 8 + shortestSymbol - 1) / shortestSymbol));
		}

	const uint32 itemTotal = (chunkTotal + kParallelInterleavedChunks - 1) / kParallelInterleavedChunks;

	const uint32 slotCount = Max_uint32 (1, Min_uint32 (itemTotal, threads * kParallelSlotItemsPerThread));

	const uint64 slotChunks = (uint64) slotCount * kParallelInterleavedChunks;

	if (slotChunks * chunkCapacity > 0xFFFFFFFF / sizeof (uint16))
		{
		ThrowMemoryFull ("Lossless JPEG scan too large for the parallel decode");
		}

	AutoPtr<dng_memory_block> differenceBlock (host.Allocate ((uint32) (slotChunks *
																		chunkCapacity *
																		sizeof (uint16))));

	std::vector<ParallelScanChunk> chunks ((size_t) slotChunks);

	for (uint64 c = 0; c < slotChunks; c++)
		{
		chunks [(size_t) c].differences = differenceBlock->Buffer_uint16 () + c * chunkCapacity;
		}

	// The rows, in bands of whole spooler rows: a band is a multiple of the
	// scan rows that span whole spooler rows.

	const uint64 spoolRowSymbols = fSpooler->RowBytes () / sizeof (uint16);

	const uint64 unitRows = ParallelUnitRows (rowSymbols, spoolRowSymbols);

	const uint64 bandRows = ParallelBandRows (unitRows);

	if ((uint64) threads * bandRows * rowSymbols > 0xFFFFFFFF / sizeof (uint16))
		{
		ThrowMemoryFull ("Lossless JPEG rows too large for the parallel decode");
		}

	AutoPtr<dng_memory_block> bandBlock (host.Allocate ((uint32) ((uint64) threads *
																  bandRows *
																  rowSymbols *
																  sizeof (uint16))));

	// The first column: the first row from the initial predictor, the rows
	// below from the sample above (DecodeFirstRow and DecodeImage).

	std::vector<uint16> firstColumn ((size_t) (rows * (uint64) components));

	// The join pass's state, touched by one thread at a time (the one that
	// joins): the bit after the true symbols so far (truth), their count
	// (index), the rows planned so far, the symbols after them (carry) and
	// the zero-bit symbols after the scan's data (endTail).

	uint64 truth = 0;

	uint64 index = 0;

	uint64 rowsPlanned = 0;

	std::vector<uint16> carry;

	std::vector<uint16> endTail;

	// The shared state, under "lock".

	std::mutex lock;

	std::condition_variable changed;

	uint32 nextItem = 0;			// the next item to decode
	uint32 releasedItems = 0;		// items whose slots are free again
	uint32 activeItems = 0;			// items being decoded
	uint32 joinedItems = 0;			// items joined, in order
	uint32 plannedItems = 0;		// items whose symbols a batch holds
	bool joining = false;			// a thread is joining
	bool lastPlanned = false;		// the last rows are planned
	bool spooled = false;			// every row went to the spooler

	std::vector<uint8> itemDone (itemTotal, 0);

	std::deque<ParallelRowBatch> batches;

	std::exception_ptr failure;

	// The chunks of item "item", in its slot.

	auto itemChunks = [&] (uint32 item,
						   uint32 &count) -> ParallelScanChunk *
		{

		const uint32 first = item * kParallelInterleavedChunks;

		count = Min_uint32 (kParallelInterleavedChunks, chunkTotal - first);

		return chunks.data () + (size_t) (item % slotCount) * kParallelInterleavedChunks;

		};

	// Four chunks per item, their symbols decoded in turn: a symbol waits on
	// the one before it, and the other chunks' fill the wait. A last item of
	// fewer chunks decodes them one after another.

	auto decodeItem = [&] (uint32 item)
		{

		uint32 count;

		ParallelScanChunk *itemChunk = itemChunks (item, count);

		for (uint32 c = 0; c < count; c++)
			{

			const ScanPiece &piece = bits.fPieces [item * kParallelInterleavedChunks + c];

			ParallelScanChunk &chunk = itemChunk [c];

			chunk.firstBit = piece.logical * 8;
			chunk.endBit   = (piece.logical + piece.length) * 8;

			chunk.capacity = Min_uint64 (symbolTotal,
										 (chunk.endBit - chunk.firstBit + shortestSymbol - 1) / shortestSymbol);

			chunk.symbolCount = 0;
			chunk.exitBit     = chunk.firstBit;
			chunk.startCount  = 0;
			chunk.joinIndex   = 0;
			chunk.joinCount   = 0;

			chunk.lead.clear ();
			chunk.tail.clear ();

			}

		if (count == kParallelInterleavedChunks)
			{

			ChunkDecode a (itemChunk [0], decodeTable, bits);
			ChunkDecode b (itemChunk [1], decodeTable, bits);
			ChunkDecode c (itemChunk [2], decodeTable, bits);
			ChunkDecode d (itemChunk [3], decodeTable, bits);

			a.StepKeepingStarts ();
			b.StepKeepingStarts ();
			c.StepKeepingStarts ();
			d.StepKeepingStarts ();

			while (a.Active () && b.Active () && c.Active () && d.Active ())
				{
				a.Step ();
				b.Step ();
				c.Step ();
				d.Step ();
				}

			a.Complete ();
			b.Complete ();
			c.Complete ();
			d.Complete ();

			}

		else
			{

			for (uint32 c = 0; c < count; c++)
				{

				ChunkDecode chunk (itemChunk [c], decodeTable, bits);

				chunk.StepKeepingStarts ();

				chunk.Complete ();

				}

			}

		};

	// The join pass over item "item", in chunk order: the true path from the
	// bit after the symbols before (truth), symbol by symbol, until it meets
	// a start of the chunk's decode. After the last item, a scan whose data
	// ends before its last symbol gets zero bits, as in DecodeImage.

	auto joinItem = [&] (uint32 item)
		{

		uint32 count;

		ParallelScanChunk *itemChunk = itemChunks (item, count);

		for (uint32 c = 0; c < count && index < symbolTotal; c++)
			{

			ParallelScanChunk &chunk = itemChunk [c];

			bool joined = false;

			uint32 start = 0;

			while (truth < chunk.endBit && index < symbolTotal)
				{

				if (!joined)
					{

					while (start < chunk.startCount && chunk.starts [start] < truth)
						{
						start++;
						}

					if (start < chunk.startCount && chunk.starts [start] == truth)
						{

						chunk.joinIndex = start;
						chunk.joinCount = Min_uint64 (chunk.symbolCount - start, symbolTotal - index);

						index += chunk.joinCount;

						truth = chunk.exitBit;

						joined = true;

						continue;

						}

					}

				uint16 difference;

				truth += DecodeScanSymbol (table,
										   bug16,
										   bits.Peek (truth),
										   difference);

				(joined ? chunk.tail : chunk.lead).push_back (difference);

				index++;

				}

			}

		if (item + 1 == itemTotal)
			{

			while (index < symbolTotal)
				{

				uint16 difference;

				truth += DecodeScanSymbol (table,
										   bug16,
										   bits.Peek (truth),
										   difference);

				endTail.push_back (difference);

				index++;

				}

			}

		};

	// A batch for the items [firstItem, endItem) just joined: the rows their
	// symbols complete (in whole units of spooler rows unless they are the
	// last), with their first column; the symbols after them carry over to
	// the next batch.

	auto planBatch = [&] (uint32 firstItem,
						  uint32 endItem,
						  ParallelRowBatch &batch)
		{

		batch.carry.swap (carry);

		batch.symbols = ScanSymbols (rowsPlanned * rowSymbols);

		batch.symbols.Append (batch.carry.data (), batch.carry.size ());

		for (uint32 item = firstItem; item < endItem; item++)
			{

			uint32 count;

			const ParallelScanChunk *itemChunk = itemChunks (item, count);

			for (uint32 c = 0; c < count; c++)
				{
				batch.symbols.Append (itemChunk [c].lead.data (), itemChunk [c].lead.size ());
				batch.symbols.Append (itemChunk [c].differences + itemChunk [c].joinIndex, itemChunk [c].joinCount);
				batch.symbols.Append (itemChunk [c].tail.data (), itemChunk [c].tail.size ());
				}

			}

		const uint64 rowsKnown = index / rowSymbols;

		batch.rowsBegin = rowsPlanned;

		batch.rowsEnd = (rowsKnown == rows) ? rows : rowsKnown - rowsKnown % unitRows;

		if (batch.rowsEnd == rows)
			{
			batch.symbols.Append (endTail.data (), endTail.size ());
			}

		batch.bandCount = (uint32) ((batch.rowsEnd - batch.rowsBegin + bandRows - 1) / bandRows);
		batch.bandsTaken = 0;
		batch.bandsDone  = 0;
		batch.endItem    = endItem;

		for (uint64 row = batch.rowsBegin; row < batch.rowsEnd; row++)
			{

			for (int32 component = 0; component < components; component++)
				{

				const uint16 predictor = row == 0
									   ? (uint16) (1 << (info.dataPrecision - info.Pt - 1))
									   : firstColumn [(size_t) ((row - 1) * components + component)];

				firstColumn [(size_t) (row * components + component)] =
					(uint16) (batch.symbols.At (row * rowSymbols + (uint64) component) + predictor);

				}

			}

		const uint64 carryFirst = batch.rowsEnd * rowSymbols;

		carry.resize ((size_t) (index - carryFirst));

		for (uint64 at = carryFirst; at < index; )
			{

			uint64 count;

			const uint16 *run = batch.symbols.Run (at, index, count);

			memcpy (carry.data () + (at - carryFirst), run, (size_t) (count * sizeof (uint16)));

			at += count;

			}

		rowsPlanned = batch.rowsEnd;

		};

	// Band "band" of a batch, on "thread": each sample from the one before
	// it of its component.

	auto spoolBand = [&] (const ParallelRowBatch &batch,
						  uint32 band,
						  uint32 thread)
		{

		uint16 *bandData = bandBlock->Buffer_uint16 () + (uint64) thread * bandRows * rowSymbols;

		const uint64 firstRow = batch.rowsBegin + (uint64) band * bandRows;

		const uint64 lastRow = Min_uint64 (firstRow + bandRows, batch.rowsEnd);

		for (uint64 row = firstRow; row < lastRow; row++)
			{

			uint16 *out = bandData + (row - firstRow) * rowSymbols;

			for (int32 component = 0; component < components; component++)
				{
				out [component] = firstColumn [(size_t) (row * components + component)];
				}

			uint64 position = (uint64) components;

			const uint64 rowFirst = row * rowSymbols;

			while (position < rowSymbols)
				{

				uint64 count;

				const uint16 *run = batch.symbols.Run (rowFirst + position, rowFirst + rowSymbols, count);

				for (uint64 k = 0; k < count; k++)
					{
					out [position + k] = (uint16) (out [position + k - components] + run [k]);
					}

				position += count;

				}

			}

		fSpooler->SpoolRows (bandData,
							 (uint32) (firstRow * rowSymbols / spoolRowSymbols),
							 (uint32) ((lastRow - firstRow) * rowSymbols / spoolRowSymbols));

		};

	// Under the lock: the batches done from the front free their items'
	// slots.

	auto releaseBatches = [&] ()
		{

		while (!batches.empty () && batches.front ().bandsDone == batches.front ().bandCount)
			{

			releasedItems = batches.front ().endItem;

			spooled = batches.front ().rowsEnd == rows;

			batches.pop_front ();

			}

		};

	// Under the lock ("held"): joins the items done in order from
	// joinedItems on, and queues their batch.

	auto joinDoneItems = [&] (std::unique_lock<std::mutex> &held)
		{

		joining = true;

		while (!lastPlanned && joinedItems < itemTotal && itemDone [joinedItems])
			{

			const uint32 firstItem = joinedItems;

			uint32 endItem = firstItem;

			while (endItem < itemTotal && itemDone [endItem])
				{
				endItem++;
				}

			held.unlock ();

			for (uint32 item = firstItem; item < endItem; item++)
				{
				joinItem (item);
				}

			ParallelRowBatch batch;

			planBatch (firstItem, endItem, batch);

			held.lock ();

			joinedItems = endItem;

			plannedItems = endItem;

			lastPlanned = batch.rowsEnd == rows;

			batches.push_back (std::move (batch));

			releaseBatches ();

			}

		joining = false;

		};

	// No items (a scan of no bits): the zero-bit symbols only.

	if (itemTotal == 0)
		{

		while (index < symbolTotal)
			{

			uint16 difference;

			truth += DecodeScanSymbol (table,
									   bug16,
									   bits.Peek (truth),
									   difference);

			endTail.push_back (difference);

			index++;

			}

		ParallelRowBatch batch;

		planBatch (0, 0, batch);

		lastPlanned = true;

		batches.push_back (std::move (batch));

		releaseBatches ();

		}

	// Every thread takes, in turn: a band of a planned batch; else the next
	// item, when its slot is free; else waits for a change. The thread that
	// finishes the next item to join joins the items done in order.

	RunParallelItems (host, threads, threads, [&] (uint32 /* item */, uint32 thread)
		{

		std::unique_lock<std::mutex> held (lock);

		try
			{

			while (!failure && !(spooled && activeItems == 0))
				{

				ParallelRowBatch *bandBatch = NULL;

				for (ParallelRowBatch &batch : batches)
					{

					if (batch.bandsTaken < batch.bandCount)
						{
						bandBatch = &batch;
						break;
						}

					}

				if (bandBatch)
					{

					const uint32 band = bandBatch->bandsTaken++;

					held.unlock ();

					spoolBand (*bandBatch, band, thread);

					held.lock ();

					bandBatch->bandsDone++;

					releaseBatches ();

					changed.notify_all ();

					continue;

					}

				if (!lastPlanned && nextItem < itemTotal && nextItem < releasedItems + slotCount)
					{

					const uint32 item = nextItem++;

					activeItems++;

					held.unlock ();

					decodeItem (item);

					held.lock ();

					itemDone [item] = 1;

					activeItems--;

					if (!joining && item == joinedItems)
						{
						joinDoneItems (held);
						}

					changed.notify_all ();

					continue;

					}

				changed.wait (held);

				}

			}

		catch (...)
			{

			if (!held.owns_lock ())
				{
				held.lock ();
				}

			if (!failure)
				{
				failure = std::current_exception ();
				}

			changed.notify_all ();

			}

		});

	if (failure)
		{
		std::rethrow_exception (failure);
		}

	}

/*****************************************************************************/

void dng_lossless_decoder::StartRead (uint32 &imageWidth,
								      uint32 &imageHeight,
								      uint32 &imageChannels)
	{ 
	
	ReadFileHeader    ();
	ReadScanHeader    ();
	DecoderStructInit ();
	HuffDecoderInit   ();
	
	imageWidth    = info.imageWidth;
	imageHeight   = info.imageHeight;
	imageChannels = info.compsInScan;
	
	}

/*****************************************************************************/

void dng_lossless_decoder::FinishRead (dng_host &host)
	{

	fDataPosition = fStream->Position ();

	const uint32 threads = ParallelItemThreads (host, 0xFFFFFFFF);

	if (CanDecodeParallel (threads))
		{

		ScanBits bits;

		uint64 markerPosition = 0;

		if (UnstuffScan (host, fWritableData, fDataPosition, fDataLength, bits, markerPosition))
			{

			DecodeImageParallel (host, bits, threads);

			// The stream stays on the marker (DecodeImage's bit reader stops
			// there at the latest).

			fStream->SetReadPosition (markerPosition);

			return;

			}

		}

	DecodeImage ();

	if (fData)
		{
		fStream->SetReadPosition (fDataPosition);
		}

	}

#undef DNG_LOSSLESS_NOINLINE

/*****************************************************************************/

void DecodeLosslessJPEG (dng_host &host,
						 dng_stream &stream,
					     dng_spooler &spooler,
					     uint32 minDecodedSize,
					     uint32 maxDecodedSize,
						 bool bug16,
						 bool streamDataWritable)
	{
	
	dng_lossless_decoder decoder (&stream,
							      &spooler,
							      bug16,
							      streamDataWritable);
	
	uint32 imageWidth;
	uint32 imageHeight;
	uint32 imageChannels;
	
	decoder.StartRead (imageWidth,
					   imageHeight,
					   imageChannels);
					   
	uint32 decodedSize = imageWidth    *
						 imageHeight   *
						 imageChannels *
						 (uint32) sizeof (uint16);
					   
	if (decodedSize < minDecodedSize ||
		decodedSize > maxDecodedSize)
		{
		ThrowBadFormat ();
		}
	
	decoder.FinishRead (host);
	
	}

/*****************************************************************************/

class dng_lossless_encoder
	{
	
	private:
	
		const uint16 *fSrcData;
		
		uint32 fSrcRows;
		uint32 fSrcCols;
		uint32 fSrcChannels;
		uint32 fSrcBitDepth;
		
		int32 fSrcRowStep;
		int32 fSrcColStep;
	
		dng_stream &fStream;
	
		HuffmanTable huffTable [4];
		
		uint32 freqCount [4] [257];
		
		// Current bit-accumulation buffer

		int32 huffPutBuffer;
		int32 huffPutBits;
		
		// Lookup table for number of bits in an 8 bit value.
		
		int numBitsTable [256];
		
	public:
	
		dng_lossless_encoder (const uint16 *srcData,
					 	      uint32 srcRows,
					 	      uint32 srcCols,
					 	      uint32 srcChannels,
					 	      uint32 srcBitDepth,
					 	      int32 srcRowStep,
					 	      int32 srcColStep,
					 	      dng_stream &stream);
		
		void Encode ();
		
	private:
	
		void EmitByte (uint8 value);
	
		void EmitBits (int code, int size);

		void FlushBits ();

		void CountOneDiff (int diff, uint32 *countTable);

		void EncodeOneDiff (int diff, HuffmanTable *dctbl);
		
		void FreqCountSet ();

		void HuffEncode ();

		void GenHuffCoding (HuffmanTable *htbl, uint32 *freq);

		void HuffOptimize ();

		void EmitMarker (JpegMarker mark);

		void Emit2bytes (int value);

		void EmitDht (int index);

		void EmitSof (JpegMarker code);

		void EmitSos ();

		void WriteFileHeader ();

		void WriteScanHeader ();

		void WriteFileTrailer ();

	};
	
/*****************************************************************************/

dng_lossless_encoder::dng_lossless_encoder (const uint16 *srcData,
											uint32 srcRows,
											uint32 srcCols,
											uint32 srcChannels,
											uint32 srcBitDepth,
											int32 srcRowStep,
											int32 srcColStep,
											dng_stream &stream)
								    
	:	fSrcData     (srcData    )
	,	fSrcRows     (srcRows    )
	,	fSrcCols     (srcCols    )
	,	fSrcChannels (srcChannels)
	,	fSrcBitDepth (srcBitDepth)
	,	fSrcRowStep  (srcRowStep )
	,	fSrcColStep  (srcColStep )
	,	fStream      (stream     )
	
	,	huffPutBuffer (0)
	,	huffPutBits   (0)
	
	{
	
    // Initialize number of bits lookup table.
    
    numBitsTable [0] = 0;
    	
    for (int i = 1; i < 256; i++)
    	{
    	
		int temp = i;
		int nbits = 1;
		
		while (temp >>= 1)
			{
	    	nbits++;
			}
			
		numBitsTable [i] = nbits;
		
    	}
    	
	}

/*****************************************************************************/

inline void dng_lossless_encoder::EmitByte (uint8 value)
	{
	
	fStream.Put_uint8 (value);
	
	}
	
/*****************************************************************************/

/*
 *--------------------------------------------------------------
 *
 * EmitBits --
 *
 *	Code for outputting bits to the file
 *
 *	Only the right 24 bits of huffPutBuffer are used; the valid
 *	bits are left-justified in this part.  At most 16 bits can be
 *	passed to EmitBits in one call, and we never retain more than 7
 *	bits in huffPutBuffer between calls, so 24 bits are
 *	sufficient.
 *
 * Results:
 *	None.
 *
 * Side effects:
 *	huffPutBuffer and huffPutBits are updated.
 *
 *--------------------------------------------------------------
 */
 
inline void dng_lossless_encoder::EmitBits (int code, int size)
	{
	
    DNG_ASSERT (size != 0, "Bad Huffman table entry");

    int putBits   = size;
	int putBuffer = code;
    
    putBits += huffPutBits;
    
    putBuffer <<= 24 - putBits;
    putBuffer |= huffPutBuffer;

    while (putBits >= 8)
    	{
    	
		uint8 c = (uint8) (putBuffer >> 16);

		// Output whole bytes we've accumulated with byte stuffing

		EmitByte (c);
		
		if (c == 0xFF)
			{
	   	 	EmitByte (0);
			}

		putBuffer <<= 8;
		putBits -= 8;
		
    	}

    huffPutBuffer = putBuffer;
    huffPutBits   = putBits;
    
	}

/*****************************************************************************/

/*
 *--------------------------------------------------------------
 *
 * FlushBits --
 *
 *	Flush any remaining bits in the bit buffer. Used before emitting
 *	a marker.
 *
 * Results:
 *	None.
 *
 * Side effects:
 *	huffPutBuffer and huffPutBits are reset
 *
 *--------------------------------------------------------------
 */

void dng_lossless_encoder::FlushBits ()
	{
	
    // The first call forces output of any partial bytes.

    EmitBits (0x007F, 7);
    
    // We can then zero the buffer.

    huffPutBuffer = 0;
    huffPutBits   = 0;
    
	}

/*****************************************************************************/

/*
 *--------------------------------------------------------------
 *
 * CountOneDiff --
 *
 *      Count the difference value in countTable.
 *
 * Results:
 *      diff is counted in countTable.
 *
 * Side effects:
 *      None. 
 *
 *--------------------------------------------------------------
 */

inline void dng_lossless_encoder::CountOneDiff (int diff, uint32 *countTable)
	{
	
    // Encode the DC coefficient difference per section F.1.2.1
     
    int temp = diff;
    
    if (temp < 0)
    	{
    	
 		temp = -temp;
 
	    }

    // Find the number of bits needed for the magnitude of the coefficient

    int nbits = temp >= 256 ? numBitsTable [temp >> 8  ] + 8
    						: numBitsTable [temp & 0xFF];
        	
    // Update count for this bit length

    countTable [nbits] ++;
    
	}

/*****************************************************************************/

/*
 *--------------------------------------------------------------
 *
 * EncodeOneDiff --
 *
 *	Encode a single difference value.
 *
 * Results:
 *	None.
 *
 * Side effects:
 *	None.
 *
 *--------------------------------------------------------------
 */

inline void dng_lossless_encoder::EncodeOneDiff (int diff, HuffmanTable *dctbl)
	{

    // Encode the DC coefficient difference per section F.1.2.1
     
    int temp  = diff;
    int temp2 = diff;
    
    if (temp < 0)
    	{
    	
		temp = -temp;
		
		// For a negative input, want temp2 = bitwise complement of
		// abs (input).  This code assumes we are on a two's complement
		// machine.

		temp2--;
		
	    }

    // Find the number of bits needed for the magnitude of the coefficient

    int nbits = temp >= 256 ? numBitsTable [temp >> 8  ] + 8
    						: numBitsTable [temp & 0xFF];

    // Emit the Huffman-coded symbol for the number of bits

    EmitBits (dctbl->ehufco [nbits],
    		  dctbl->ehufsi [nbits]);

    // Emit that number of bits of the value, if positive,
    // or the complement of its magnitude, if negative.
    
    // If the number of bits is 16, there is only one possible difference
    // value (-32786), so the lossless JPEG spec says not to output anything
    // in that case.  So we only need to output the diference value if
    // the number of bits is between 1 and 15.

    if (nbits & 15)
    	{
    	
		EmitBits (temp2 & (0x0FFFF >> (16 - nbits)),
				  nbits);
		
		}

	}

/*****************************************************************************/

/*
 *--------------------------------------------------------------
 *
 * FreqCountSet --
 *
 *      Count the times each category symbol occurs in this image.
 *
 * Results:
 *	None.
 *
 * Side effects:
 *	The freqCount has counted all category 
 *	symbols appeared in the image.        
 *
 *--------------------------------------------------------------
 */

void dng_lossless_encoder::FreqCountSet ()
	{
    
	memset (freqCount, 0, sizeof (freqCount));
	
	DNG_ASSERT ((int32)fSrcRows >= 0, "dng_lossless_encoder::FreqCountSet: fSrcRpws too large.");

    for (int32 row = 0; row < (int32)fSrcRows; row++)
    	{
    	
		const uint16 *sPtr = fSrcData + row * fSrcRowStep;
		
		// Initialize predictors for this row.
		
		int32 predictor [4] = { 0, 0, 0, 0 };
		
		for (int32 channel = 0; channel < (int32)fSrcChannels; channel++)
			{
			
			if (row == 0)
				predictor [channel] = 1 << (fSrcBitDepth - 1);
				
			else
				predictor [channel] = sPtr [channel - fSrcRowStep];
			
			}
			
		// Unroll most common case of two channels
		
		if (fSrcChannels == 2)
			{
			
			int32 pred0 = predictor [0];
			int32 pred1 = predictor [1];
			
			uint32 srcCols    = fSrcCols;
			int32  srcColStep = fSrcColStep;
			
	    	for (uint32 col = 0; col < srcCols; col++)
	    		{
	    		
    			int32 pixel0 = sPtr [0];
				int32 pixel1 = sPtr [1];
    			
    			int16 diff0 = (int16) (pixel0 - pred0);
    			int16 diff1 = (int16) (pixel1 - pred1);
    			
    			CountOneDiff (diff0, freqCount [0]);
    			CountOneDiff (diff1, freqCount [1]);
    			
    			pred0 = pixel0;
   				pred1 = pixel1;
	    			
	    		sPtr += srcColStep;
	    			
	    		}
			
			}
			
		// General case.
			
		else
			{
			
	    	for (uint32 col = 0; col < fSrcCols; col++)
	    		{
	    		
	    		for (uint32 channel = 0; channel < fSrcChannels; channel++)
	    			{
	    			
	    			int32 pixel = sPtr [channel];
	    			
	    			int16 diff = (int16) (pixel - predictor [channel]);
	    			
	    			CountOneDiff (diff, freqCount [channel]);
	    			
	    			predictor [channel] = pixel;
	    			
	    			}
	    			
	    		sPtr += fSrcColStep;
	    			
	    		}
	    		
	    	}
    		
    	}

	}

/*****************************************************************************/

/*
 *--------------------------------------------------------------
 *
 * HuffEncode --
 *
 *      Encode and output Huffman-compressed image data.
 *
 * Results:
 *      None.
 *
 * Side effects:
 *      None.
 *
 *--------------------------------------------------------------
 */

void dng_lossless_encoder::HuffEncode ()
	{
    
	DNG_ASSERT ((int32)fSrcRows >= 0, "dng_lossless_encoder::HuffEncode: fSrcRows too large.");

	for (int32 row = 0; row < (int32)fSrcRows; row++)
    	{
    	
		const uint16 *sPtr = fSrcData + row * fSrcRowStep;
		
		// Initialize predictors for this row.
		
		int32 predictor [4] = { 0, 0, 0, 0 };
		
		for (int32 channel = 0; channel < (int32)fSrcChannels; channel++)
			{
			
			if (row == 0)
				predictor [channel] = 1 << (fSrcBitDepth - 1);
				
			else
				predictor [channel] = sPtr [channel - fSrcRowStep];
			
			}
			
		// Unroll most common case of two channels
		
		if (fSrcChannels == 2)
			{
			
			int32 pred0 = predictor [0];
			int32 pred1 = predictor [1];
			
			uint32 srcCols    = fSrcCols;
			int32  srcColStep = fSrcColStep;
			
	    	for (uint32 col = 0; col < srcCols; col++)
	    		{
	    		
    			int32 pixel0 = sPtr [0];
				int32 pixel1 = sPtr [1];
    			
    			int16 diff0 = (int16) (pixel0 - pred0);
    			int16 diff1 = (int16) (pixel1 - pred1);
    			
    			EncodeOneDiff (diff0, &huffTable [0]);
   				EncodeOneDiff (diff1, &huffTable [1]);
    			
    			pred0 = pixel0;
   				pred1 = pixel1;
	    			
	    		sPtr += srcColStep;
	    			
	    		}
			
			}
			
		// General case.
			
		else
			{
			
	    	for (uint32 col = 0; col < fSrcCols; col++)
	    		{
	    		
	    		for (uint32 channel = 0; channel < fSrcChannels; channel++)
	    			{
	    			
	    			int32 pixel = sPtr [channel];
	    			
	    			int16 diff = (int16) (pixel - predictor [channel]);
	    			
    				EncodeOneDiff (diff, &huffTable [channel]);
	    			
	    			predictor [channel] = pixel;
	    			
	    			}
	    			
	    		sPtr += fSrcColStep;
	    			
	    		}
	    		
	    	}
    		
    	}
  
    FlushBits ();
    
	}

/*****************************************************************************/

/*
 *--------------------------------------------------------------
 *
 * GenHuffCoding --
 *
 * 	Generate the optimal coding for the given counts. 
 *	This algorithm is explained in section K.2 of the
 *	JPEG standard. 
 *
 * Results:
 *      htbl->bits and htbl->huffval are constructed.
 *
 * Side effects:
 *      None.
 *
 *--------------------------------------------------------------
 */

void dng_lossless_encoder::GenHuffCoding (HuffmanTable *htbl, uint32 *freq)
	{
	
	int i;
	int j;
	
	const int MAX_CLEN = 32;     	// assumed maximum initial code length
	
	uint8 bits [MAX_CLEN + 1];	// bits [k] = # of symbols with code length k
	short codesize [257];			// codesize [k] = code length of symbol k
	short others   [257];			// next symbol in current branch of tree
	
	memset (bits    , 0, sizeof (bits    ));
  	memset (codesize, 0, sizeof (codesize));
	
	for (i = 0; i < 257; i++)
		others [i] = -1;			// init links to empty

	// Including the pseudo-symbol 256 in the Huffman procedure guarantees
	// that no real symbol is given code-value of all ones, because 256
	// will be placed in the largest codeword category.

	freq [256] = 1;					// make sure there is a nonzero count

	// Huffman's basic algorithm to assign optimal code lengths to symbols
	
	while (true)
		{

		// Find the smallest nonzero frequency, set c1 = its symbol.
		// In case of ties, take the larger symbol number.

		int c1 = -1;
		
		uint32 v = 0xFFFFFFFF;
		
		for (i = 0; i <= 256; i++)
			{
			
			if (freq [i] && freq [i] <= v)
				{
				v = freq [i];
				c1 = i;
				}
	
			}

		// Find the next smallest nonzero frequency, set c2 = its symbol.
		// In case of ties, take the larger symbol number.

		int c2 = -1;
		
		v = 0xFFFFFFFF;
		
		for (i = 0; i <= 256; i++)
			{
			
      		if (freq [i] && freq [i] <= v && i != c1) 
      			{
				v = freq [i];
				c2 = i;
				}
				
			}

		// Done if we've merged everything into one frequency.

		if (c2 < 0)
      		break;
    
 		// Else merge the two counts/trees.

		freq [c1] += freq [c2];
		freq [c2] = 0;

		// Increment the codesize of everything in c1's tree branch.

		codesize [c1] ++;
		
		while (others [c1] >= 0)
			{
			c1 = others [c1];
			codesize [c1] ++;
    		}
    
		// chain c2 onto c1's tree branch 

		others [c1] = (short) c2;
    
		// Increment the codesize of everything in c2's tree branch.

		codesize [c2] ++;
		
		while (others [c2] >= 0) 
			{
			c2 = others [c2];
			codesize [c2] ++;
			}

		}

	// Now count the number of symbols of each code length.

	for (i = 0; i <= 256; i++)
		{
		
		if (codesize [i])
			{

 			// The JPEG standard seems to think that this can't happen,
			// but I'm paranoid...
			
			if (codesize [i] > MAX_CLEN)
				{
       
       			DNG_REPORT ("Huffman code size table overflow");
       			
       			ThrowProgramError ();
       			
       			}

			bits [codesize [i]]++;
			
			}

		}

	// JPEG doesn't allow symbols with code lengths over 16 bits, so if the pure
	// Huffman procedure assigned any such lengths, we must adjust the coding.
	// Here is what the JPEG spec says about how this next bit works:
	// Since symbols are paired for the longest Huffman code, the symbols are
	// removed from this length category two at a time.  The prefix for the pair
	// (which is one bit shorter) is allocated to one of the pair; then,
	// skipping the BITS entry for that prefix length, a code word from the next
	// shortest nonzero BITS entry is converted into a prefix for two code words
	// one bit longer.
  
	for (i = MAX_CLEN; i > 16; i--)
		{
		
		while (bits [i] > 0)
			{
			
			// Kludge: I have never been able to test this logic, and there
			// are comments on the web that this encoder has bugs with 16-bit
			// data, so just throw an error if we get here and revert to a
			// default table.	 - tknoll 12/1/03.
			
       		DNG_REPORT ("Info: Optimal huffman table bigger than 16 bits");
        	
 			ThrowProgramError ();
			
			// Original logic:
			
			j = i - 2;		// find length of new prefix to be used
			
			while (bits [j] == 0)
				j--;
      
			bits [i    ] -= 2;		// remove two symbols
			bits [i - 1] ++;		// one goes in this length
			bits [j + 1] += 2;		// two new symbols in this length
			bits [j    ] --;		// symbol of this length is now a prefix
			
			}
			
		}

	// Remove the count for the pseudo-symbol 256 from
	// the largest codelength.
	
	while (bits [i] == 0)		// find largest codelength still in use
    	i--;
    	
	bits [i] --;
  
	// Return final symbol counts (only for lengths 0..16).

	memcpy (htbl->bits, bits, sizeof (htbl->bits));
  
 	// Return a list of the symbols sorted by code length. 
	// It's not real clear to me why we don't need to consider the codelength
	// changes made above, but the JPEG spec seems to think this works.
   
	int p = 0;
	
	for (i = 1; i <= MAX_CLEN; i++)
		{
		
		for (j = 0; j <= 255; j++)
			{
			
			if (codesize [j] == i)
				{
				htbl->huffval [p] = (uint8) j;
				p++;
				}

    		}
    		
  		}
 
	}

/*****************************************************************************/

/*
 *--------------------------------------------------------------
 *
 * HuffOptimize --
 *
 *	Find the best coding parameters for a Huffman-coded scan.
 *	When called, the scan data has already been converted to
 *	a sequence of MCU groups of source image samples, which
 *	are stored in a "big" array, mcuTable.
 *
 *	It counts the times each category symbol occurs. Based on
 *	this counting, optimal Huffman tables are built. Then it
 *	uses this optimal Huffman table and counting table to find
 *	the best PSV. 
 *
 * Results:
 *	Optimal Huffman tables are retured in cPtr->dcHuffTblPtrs[tbl].
 *	Best PSV is retured in cPtr->Ss.
 *
 * Side effects:
 *	None.
 *
 *--------------------------------------------------------------
 */

void dng_lossless_encoder::HuffOptimize ()
	{
	
    // Collect the frequency counts.
     
	FreqCountSet ();
	
	// Generate Huffman encoding tables.
	
	for (uint32 channel = 0; channel < fSrcChannels; channel++)
		{
		
		try
			{
			
        	GenHuffCoding (&huffTable [channel], freqCount [channel]);
        	
        	}
        	
        catch (...)
        	{
        	
        	DNG_REPORT ("Info: Reverting to default huffman table");
        	
        	for (uint32 j = 0; j <= 256; j++)
        		{
        		
        		freqCount [channel] [j] = (j <= 16 ? 1 : 0);
        		
        		}
        	
        	GenHuffCoding (&huffTable [channel], freqCount [channel]);
        	
        	}
        
        FixHuffTbl (&huffTable [channel]);
        
		}
 
	}

/*****************************************************************************/

/*
 *--------------------------------------------------------------
 *
 * EmitMarker --
 *
 *	Emit a marker code into the output stream.
 *
 * Results:
 *	None.
 *
 * Side effects:
 *	None.
 *
 *--------------------------------------------------------------
 */

void dng_lossless_encoder::EmitMarker (JpegMarker mark)
	{
	
    EmitByte (0xFF);
    EmitByte ((uint8) mark);
    
	}

/*****************************************************************************/

/*
 *--------------------------------------------------------------
 *
 * Emit2bytes --
 *
 *	Emit a 2-byte integer; these are always MSB first in JPEG
 *	files
 *
 * Results:
 *	None.
 *
 * Side effects:
 *	None.
 *
 *--------------------------------------------------------------
 */

void dng_lossless_encoder::Emit2bytes (int value)
	{
	
    EmitByte ((value >> 8) & 0xFF);
    EmitByte (value & 0xFF);
 
	}

/*****************************************************************************/

/*
 *--------------------------------------------------------------
 *
 * EmitDht --
 *
 *	Emit a DHT marker, follwed by the huffman data.
 *
 * Results:
 *	None
 *
 * Side effects:
 *	None
 *
 *--------------------------------------------------------------
 */
 
void dng_lossless_encoder::EmitDht (int index)
	{
	
	int i;
	
    HuffmanTable *htbl = &huffTable [index];
    
 	EmitMarker (M_DHT);

    int length = 0;
    
	for (i = 1; i <= 16; i++)
	    length += htbl->bits [i];

	Emit2bytes (length + 2 + 1 + 16);
	
	EmitByte ((uint8) index);

	for (i = 1; i <= 16; i++)
	    EmitByte (htbl->bits [i]);

	for (i = 0; i < length; i++)
	    EmitByte (htbl->huffval [i]);

	}

/*****************************************************************************/

/*
 *--------------------------------------------------------------
 *
 * EmitSof --
 *
 *	Emit a SOF marker plus data.
 *
 * Results:
 *	None.
 *
 * Side effects:
 *	None.
 *
 *--------------------------------------------------------------
 */

void dng_lossless_encoder::EmitSof (JpegMarker code)
	{
	
    EmitMarker (code);

    Emit2bytes (3 * fSrcChannels + 2 + 5 + 1);	// length

    EmitByte ((uint8) fSrcBitDepth);
    
    Emit2bytes (fSrcRows);
    Emit2bytes (fSrcCols);

    EmitByte ((uint8) fSrcChannels);

    for (uint32 i = 0; i < fSrcChannels; i++)
    	{
    	
		EmitByte ((uint8) i);
		
		EmitByte ((uint8) ((1 << 4) + 1));		// Not subsampled.
		   		 
        EmitByte (0);					// Tq shall be 0 for lossless.
        
    	}
   
	}

/*****************************************************************************/

/*
 *--------------------------------------------------------------
 *
 * EmitSos --
 *
 *	Emit a SOS marker plus data.
 *
 * Results:
 *	None.
 *
 * Side effects:
 *	None.
 *
 *--------------------------------------------------------------
 */

void dng_lossless_encoder::EmitSos ()
	{
	
    EmitMarker (M_SOS);

    Emit2bytes (2 * fSrcChannels + 2 + 1 + 3);	// length

    EmitByte ((uint8) fSrcChannels);			// Ns

    for (uint32 i = 0; i < fSrcChannels; i++) 
    	{ 
    	
    	// Cs,Td,Ta
    	
		EmitByte ((uint8) i);
		EmitByte ((uint8) (i << 4));
		
    	}

    EmitByte (1);		// PSV - hardcoded - tknoll
    EmitByte (0);	    // Spectral selection end  - Se
    EmitByte (0);  		// The point transform parameter 
    
	}

/*****************************************************************************/

/*
 *--------------------------------------------------------------
 *
 * WriteFileHeader --
 *
 *	Write the file header.
 *
 * Results:
 *	None.
 *
 * Side effects:
 *	None.
 *
 *--------------------------------------------------------------
 */

void dng_lossless_encoder::WriteFileHeader ()
	{
	
    EmitMarker (M_SOI);		// first the SOI
    
    EmitSof (M_SOF3);
    
	}

/*****************************************************************************/

/*
 *--------------------------------------------------------------
 *
 * WriteScanHeader --
 *
 *	Write the start of a scan (everything through the SOS marker).
 *
 * Results:
 *	None.
 *
 * Side effects:
 *	None.
 *
 *--------------------------------------------------------------
 */

void dng_lossless_encoder::WriteScanHeader ()
	{

    // Emit Huffman tables.
    
    for (uint32 i = 0; i < fSrcChannels; i++)
    	{
    	
		EmitDht (i);
		
    	}

	EmitSos ();
     
	}

/*****************************************************************************/

/*
 *--------------------------------------------------------------
 *
 * WriteFileTrailer --
 *
 *	Write the End of image marker at the end of a JPEG file.
 *
 * Results:
 *	None.
 *
 * Side effects:
 *	None.
 *
 *--------------------------------------------------------------
 */

void dng_lossless_encoder::WriteFileTrailer ()
	{
	
    EmitMarker (M_EOI);
    
	}

/*****************************************************************************/

void dng_lossless_encoder::Encode ()
	{
	
	DNG_ASSERT (fSrcChannels <= 4, "Too many components in scan");
    
	// Count the times each difference category occurs. 
	// Construct the optimal Huffman table.
    
	HuffOptimize ();

    // Write the frame and scan headers.

    WriteFileHeader (); 
    
    WriteScanHeader ();

    // Encode the image.
    
    HuffEncode ();

    // Clean up everything.
    
	WriteFileTrailer ();

	}

/*****************************************************************************/

void EncodeLosslessJPEG (const uint16 *srcData,
						 uint32 srcRows,
						 uint32 srcCols,
						 uint32 srcChannels,
						 uint32 srcBitDepth,
						 int32 srcRowStep,
						 int32 srcColStep,
						 dng_stream &stream)
	{
	
	dng_lossless_encoder encoder (srcData,
							      srcRows,
							      srcCols,
							      srcChannels,
							      srcBitDepth,
							      srcRowStep,
							      srcColStep,
							      stream);

	encoder.Encode ();
	
    }

/*****************************************************************************/
