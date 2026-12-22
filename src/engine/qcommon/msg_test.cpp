/*
===========================================================================
Daemon BSD Source Code
Copyright (c) 2026, Daemon Developers
All rights reserved.

Redistribution and use in source and binary forms, with or without
modification, are permitted provided that the following conditions are met:
    * Redistributions of source code must retain the above copyright
      notice, this list of conditions and the following disclaimer.
    * Redistributions in binary form must reproduce the above copyright
      notice, this list of conditions and the following disclaimer in the
      documentation and/or other materials provided with the distribution.
    * Neither the name of the Daemon developers nor the
      names of its contributors may be used to endorse or promote products
      derived from this software without specific prior written permission.

THIS SOFTWARE IS PROVIDED BY THE COPYRIGHT HOLDERS AND CONTRIBUTORS "AS IS" AND
ANY EXPRESS OR IMPLIED WARRANTIES, INCLUDING, BUT NOT LIMITED TO, THE IMPLIED
WARRANTIES OF MERCHANTABILITY AND FITNESS FOR A PARTICULAR PURPOSE ARE
DISCLAIMED. IN NO EVENT SHALL DAEMON DEVELOPERS BE LIABLE FOR ANY
DIRECT, INDIRECT, INCIDENTAL, SPECIAL, EXEMPLARY, OR CONSEQUENTIAL DAMAGES
(INCLUDING, BUT NOT LIMITED TO, PROCUREMENT OF SUBSTITUTE GOODS OR SERVICES;
LOSS OF USE, DATA, OR PROFITS; OR BUSINESS INTERRUPTION) HOWEVER CAUSED AND
ON ANY THEORY OF LIABILITY, WHETHER IN CONTRACT, STRICT LIABILITY, OR TORT
(INCLUDING NEGLIGENCE OR OTHERWISE) ARISING IN ANY WAY OUT OF THE USE OF THIS
SOFTWARE, EVEN IF ADVISED OF THE POSSIBILITY OF SUCH DAMAGE.
===========================================================================
*/

// Reading and writing network messages must stay inside the message: CVE-2017-11721.
//
// The messages end exactly at the end of a heap block, so that AddressSanitizer reports any
// access outside. Without it, a read past the end is seen by its result depending on what
// follows the message.

#include <random>
#include <vector>

#include <gtest/gtest.h>
#include <gmock/gmock.h>

#include "qcommon/q_shared.h"
#include "qcommon.h"

namespace {

// Starts reading a message that was already received
msg_t Received( std::vector<byte> &data, int size, bool oob )
{
	msg_t msg;
	MSG_Init( &msg, data.data(), data.size() );
	msg.cursize = size;

	if ( oob )
	{
		MSG_BeginReadingOOB( &msg );
	}
	else
	{
		MSG_BeginReading( &msg );
	}

	return msg;
}

bool PastEnd( const msg_t &msg )
{
	return msg.readcount > msg.cursize;
}

TEST(MsgTest, RoundTripOfFullMessage)
{
	std::mt19937 rng( 1 );
	const int widths[] = { 1, 5, 8, 13, 16, 32 };

	for ( int size : { 64, 1400, MAX_MSGLEN } )
	{
		std::vector<byte> data( size );
		std::vector<std::pair<int, int>> written;
		msg_t msg;
		MSG_Init( &msg, data.data(), data.size() );

		while ( true )
		{
			int bits = widths[ rng() % ARRAY_LEN( widths ) ];
			int value = rng() & ( 0xffffffffu >> ( 32 - bits ) );
			MSG_WriteBits( &msg, value, bits );

			if ( msg.overflowed )
			{
				break;
			}

			written.emplace_back( value, bits );
		}

		ASSERT_LE( msg.cursize, size );
		// nothing after the message, as in a packet that was received
		data.resize( msg.cursize );
		data.shrink_to_fit();
		msg = Received( data, data.size(), false );

		for ( const auto &item : written )
		{
			ASSERT_EQ( MSG_ReadBits( &msg, item.second ), item.first );
			ASSERT_FALSE( PastEnd( msg ) );
		}
	}
}

TEST(MsgTest, ReadPastEnd)
{
	for ( bool oob : { false, true } )
	{
		for ( int bits : { 1, 7, 8, 13, 16, 32, -16 } )
		{
			if ( oob && ( bits & 7 ) )
			{
				continue; // not possible in out of band messages
			}

			for ( int size : { 0, 1, 3, 100 } )
			{
				// set bits after the message
				std::vector<byte> data( size + 64, 0xff );
				msg_t msg = Received( data, size, oob );

				for ( int i = 0; i < size * 8 && !PastEnd( msg ); i++ )
				{
					MSG_ReadBits( &msg, bits );
				}

				for ( int i = 0; i < 1000; i++ )
				{
					ASSERT_EQ( MSG_ReadBits( &msg, bits ), 0 ) << bits << " bits, size " << size;
					ASSERT_TRUE( PastEnd( msg ) );
				}

				ASSERT_EQ( MSG_ReadByte( &msg ), -1 );
				ASSERT_EQ( MSG_ReadShort( &msg ), -1 );
				ASSERT_EQ( MSG_ReadLong( &msg ), -1 );
				ASSERT_STREQ( MSG_ReadString( &msg ), "" );
			}
		}
	}
}

TEST(MsgTest, OutOfBandValueCutOff)
{
	std::vector<byte> data{ 1, 2, 3, 4, 5, 6 };
	msg_t msg = Received( data, 6, true );
	ASSERT_EQ( MSG_ReadLong( &msg ), 0x04030201 );
	ASSERT_EQ( MSG_ReadShort( &msg ), 0x0605 );
	ASSERT_FALSE( PastEnd( msg ) );

	msg = Received( data, 6, true );
	ASSERT_EQ( MSG_ReadLong( &msg ), 0x04030201 );
	ASSERT_EQ( MSG_ReadLong( &msg ), -1 );
	ASSERT_TRUE( PastEnd( msg ) );
}

// What the server reads from a client: up to 32 movement commands. MSG_ReadDeltaUsercmd reads
// all fields of a command without looking for the end of the message.
std::vector<int> ReadUsercmds( std::vector<byte> &data, int size, int start )
{
	msg_t msg = Received( data, size, false );
	msg.readcount = start;
	msg.bit = start * 8;

	std::vector<int> result;
	usercmd_t from{};

	for ( int i = 0; i < MAX_PACKET_USERCMDS; i++ )
	{
		usercmd_t to{};
		MSG_ReadDeltaUsercmd( &msg, &from, &to );
		result.insert( result.end(), { to.serverTime, to.angles[ 0 ], to.angles[ 1 ], to.angles[ 2 ],
			to.forwardmove, to.rightmove, to.upmove, to.weapon, to.flags } );
		result.insert( result.end(), std::begin( to.buttons ), std::end( to.buttons ) );
		from = to;
	}

	result.push_back( PastEnd( msg ) );
	return result;
}

TEST(MsgTest, RandomUsercmds)
{
	std::mt19937 rng( 2 );

	for ( int i = 0; i < 3000; i++ )
	{
		// every tenth message fills the largest buffer
		int size = i % 10 ? 1 + rng() % 600 : MAX_MSGLEN;
		int start = std::max( 0, size - 1 - int( rng() % 600 ) );

		std::vector<byte> data( size );

		for ( byte &b : data )
		{
			b = rng();
		}

		std::vector<byte> zeros = data;
		std::vector<byte> ones = data;
		zeros.resize( size + 4096, 0 );
		ones.resize( size + 4096, 0xff );

		// the result must not depend on what follows the message
		std::vector<int> expected = ReadUsercmds( zeros, size, start );
		ASSERT_EQ( ReadUsercmds( ones, size, start ), expected ) << "message " << i;
		ASSERT_EQ( ReadUsercmds( data, size, start ), expected ) << "message " << i;
	}
}

} // namespace
