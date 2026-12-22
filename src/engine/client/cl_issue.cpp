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

/*
Issue reports that a game's cgame writes: the cgame writes game/issues/<stamp>.json and takes the
screenshots screenshots/<product>-issue-<stamp>.png and ...-<stamp>-marked.png, then runs
"issueReport <stamp>". A worker thread packs these with the log file and a description of the
computer into issues/issue-<stamp>.zip, removes the cgame's files, and uploads the ZIP with WebDAV
to issue.uploadURL/<player>/, where <player> is the player's name, or the name of the user on the
computer while the player has no name of their own. ZIPs that could not be uploaded are uploaded
when the next report is made or when the game starts again; issues/uploaded.txt lists the ones
that were.
*/

#include "client.h"
#include "common/FileSystem.h"
#include "framework/CommandSystem.h"
#include "framework/LogSystem.h"
#include <zlib.h>

#include <atomic>
#include <condition_variable>
#include <ctime>
#include <mutex>
#include <thread>

#ifdef _WIN32
#include <windows.h>
#include <winhttp.h>
// names of FS::HomePath that windows.h makes macros of
#undef MoveFile
#undef DeleteFile
#else
#include <curl/curl.h>
#include <pwd.h>
#include <sys/utsname.h>
#include <unistd.h>
#endif

#if defined( __i386__ ) || defined( __x86_64__ )
#include <cpuid.h>
#define ISSUE_CPUID 1
#endif

// a game sets the place of its reports with a compile definition
#ifndef ISSUE_UPLOAD_URL
#define ISSUE_UPLOAD_URL ""
#endif

std::string R_GraphicsSummary();

namespace {

Log::Logger issueLogger( "client.issue", "", Log::Level::NOTICE );

Cvar::Cvar<std::string> issue_uploadURL( "issue.uploadURL",
	"WebDAV folder that issue reports are uploaded to (in a folder of the player's name); empty: none",
	Cvar::NONE, ISSUE_UPLOAD_URL );

const size_t MAX_LOG_BYTES = 16 << 20;  // of a longer log the start and the end

// what the main thread hands to the worker
struct {
	std::mutex mutex;
	std::condition_variable wake;
	bool work = false;       // a report was made, or the game started: pack and upload
	bool busy = false;
	bool quit = false;
	std::string user;        // the folder of the uploads
	std::string system;      // system.txt of the reports
	std::string logFile;
	std::string url;
	std::vector<std::string> messages;  // printed by the main thread
} shared;

std::thread* worker;           // never destroyed: a thread still running at exit would abort the game
std::atomic<bool> abortTransfer{ false };

void Message( std::string text ) {
	std::lock_guard<std::mutex> lock( shared.mutex );
	shared.messages.push_back( std::move( text ) );
}

// ---------------------------------------------------------------- the computer

std::string OSUserName() {
#ifdef _WIN32
	wchar_t name[ 257 ];
	DWORD len = ARRAY_LEN( name );
	if ( GetUserNameW( name, &len ) ) {
		char utf8[ 1024 ];
		int n = WideCharToMultiByte( CP_UTF8, 0, name, -1, utf8, sizeof( utf8 ), nullptr, nullptr );
		if ( n > 1 ) {
			return utf8;
		}
	}
	const char* env = getenv( "USERNAME" );
#else
	if ( const passwd* pw = getpwuid( getuid() ) ) {
		if ( pw->pw_name && *pw->pw_name ) {
			return pw->pw_name;
		}
	}
	const char* env = getenv( "USER" );
#endif
	return env ? env : "";
}

// letters, digits, '-', '_' and '.' are kept, everything else becomes '_'
std::string FolderName( const std::string& name ) {
	std::string out;
	for ( unsigned char c : name ) {
		bool keep = ( c >= 'a' && c <= 'z' ) || ( c >= 'A' && c <= 'Z' ) || ( c >= '0' && c <= '9' )
			|| c == '-' || c == '_' || c == '.';
		char ch = keep ? c : '_';
		if ( ch == '_' && !out.empty() && out.back() == '_' ) {
			continue;
		}
		out += ch;
	}
	while ( !out.empty() && ( out.front() == '.' || out.front() == '_' ) ) {
		out.erase( 0, 1 );
	}
	while ( !out.empty() && ( out.back() == '.' || out.back() == '_' ) ) {
		out.pop_back();
	}
	return out.substr( 0, 48 );
}

// the player's name; while it is the default one, the name of the user on the computer
std::string UploadFolder() {
	std::string player = FolderName( Color::StripColors( Cvar::GetValue( "name" ) ) );
	if ( !player.empty() && !Str::IsIEqual( player, UNNAMED_PLAYER ) ) {
		return player;
	}
	std::string user = FolderName( OSUserName() );
	return user.empty() ? "unknown" : user;
}

std::string OSDescription() {
#ifdef _WIN32
	std::string s = "Windows";
	using RtlGetVersionFn = LONG ( WINAPI* )( OSVERSIONINFOW* );
	HMODULE ntdll = GetModuleHandleW( L"ntdll.dll" );
	auto rtlGetVersion = ntdll ? reinterpret_cast<RtlGetVersionFn>(
		reinterpret_cast<void*>( GetProcAddress( ntdll, "RtlGetVersion" ) ) ) : nullptr;
	OSVERSIONINFOW v = {};
	v.dwOSVersionInfoSize = sizeof( v );
	if ( rtlGetVersion && rtlGetVersion( &v ) == 0 ) {
		// Windows 11 still says 10.0: its builds begin at 22000
		if ( v.dwMajorVersion == 10 ) {
			s += v.dwBuildNumber >= 22000 ? " 11" : " 10";
		}
		s += Str::Format( " (%lu.%lu build %lu)", v.dwMajorVersion, v.dwMinorVersion, v.dwBuildNumber );
	}
	char display[ 64 ];
	DWORD size = sizeof( display );
	if ( RegGetValueA( HKEY_LOCAL_MACHINE, "SOFTWARE\\Microsoft\\Windows NT\\CurrentVersion", "DisplayVersion",
	                   RRF_RT_REG_SZ, nullptr, display, &size ) == ERROR_SUCCESS ) {
		s += Str::Format( " %s", display );
	}
	return s;
#else
	std::string s;
	std::error_code err;
	std::string release = FS::RawPath::OpenRead( "/etc/os-release", err ).ReadAll( err );
	size_t at = release.find( "PRETTY_NAME=" );
	if ( !err && at != std::string::npos ) {
		size_t end = release.find( '\n', at );
		s = release.substr( at + 12, end == std::string::npos ? std::string::npos : end - at - 12 );
		s.erase( std::remove( s.begin(), s.end(), '"' ), s.end() );
	}
	utsname u;
	if ( uname( &u ) == 0 ) {
		s += Str::Format( "%s(%s %s %s)", s.empty() ? "" : " ", u.sysname, u.release, u.machine );
	}
	return s;
#endif
}

std::string CPUDescription() {
	std::string name;
#ifdef ISSUE_CPUID
	unsigned regs[ 12 ];
	if ( __get_cpuid_max( 0x80000000, nullptr ) >= 0x80000004 ) {
		for ( unsigned i = 0; i < 3; i++ ) {
			__get_cpuid( 0x80000002 + i, &regs[ i * 4 ], &regs[ i * 4 + 1 ], &regs[ i * 4 + 2 ], &regs[ i * 4 + 3 ] );
		}
		name.assign( reinterpret_cast<const char*>( regs ), sizeof( regs ) );
		name = name.c_str();
	}
#endif
#ifndef _WIN32
	if ( name.empty() ) {
		std::error_code err;
		std::string info = FS::RawPath::OpenRead( "/proc/cpuinfo", err ).ReadAll( err );
		size_t at = info.find( "model name" );
		if ( !err && at != std::string::npos ) {
			size_t colon = info.find( ':', at ), end = info.find( '\n', at );
			if ( colon != std::string::npos && colon < end ) {
				name = info.substr( colon + 1, end - colon - 1 );
			}
		}
	}
#endif
	while ( !name.empty() && name.front() == ' ' ) {
		name.erase( 0, 1 );
	}
	while ( !name.empty() && name.back() == ' ' ) {
		name.pop_back();
	}
	return Str::Format( "%s, %u threads", name.empty() ? "unknown" : name, std::thread::hardware_concurrency() );
}

std::string RAMDescription() {
	uint64_t bytes = 0;
#ifdef _WIN32
	MEMORYSTATUSEX m = {};
	m.dwLength = sizeof( m );
	if ( GlobalMemoryStatusEx( &m ) ) {
		bytes = m.ullTotalPhys;
	}
#else
	long pages = sysconf( _SC_PHYS_PAGES ), pageSize = sysconf( _SC_PAGE_SIZE );
	if ( pages > 0 && pageSize > 0 ) {
		bytes = uint64_t( pages ) * uint64_t( pageSize );
	}
#endif
	return bytes ? Str::Format( "%.1f GiB", bytes / double( 1 << 30 ) ) : "unknown";
}

std::string SystemDescription() {
	std::string s;
	s += "Game: " CLIENT_WINDOW_TITLE ", package " + Cvar::GetValue( "fs_basepak" ) + "\n";
	s += "Engine: " + Cvar::GetValue( "version" ) + "\n";
	s += "OS: " + OSDescription() + "\n";
	s += "CPU: " + CPUDescription() + "\n";
	s += "RAM: " + RAMDescription() + "\n";
	s += R_GraphicsSummary();
	s += "Player: " + Color::StripColors( Cvar::GetValue( "name" ) ) + "\n";
	s += "OS user: " + OSUserName() + "\n";
	return s;
}

// ---------------------------------------------------------------- the ZIP file

void Put16( std::string& s, unsigned v ) { s += char( v & 255 ); s += char( ( v >> 8 ) & 255 ); }
void Put32( std::string& s, uint32_t v ) { Put16( s, v & 0xffff ); Put16( s, v >> 16 ); }

class ZipWriter {
public:
	// compress: deflate (text), else stored (pictures that are compressed already)
	void Add( const std::string& name, const std::string& data, bool compress ) {
		std::string deflated;
		bool deflate = compress && Deflate( data, deflated ) && deflated.size() < data.size();
		const std::string& packed = deflate ? deflated : data;
		unsigned method = deflate ? 8 : 0;
		uint32_t crc = crc32( 0, reinterpret_cast<const Bytef*>( data.data() ), data.size() );
		std::string header;
		Header( header, method, crc, packed.size(), data.size(), name );
		std::string central;
		Put32( central, 0x02014b50 );
		Put16( central, 20 );  // made by: MS-DOS, 2.0
		central += header.substr( 4, 24 );  // version needed .. name length
		Put16( central, 0 );   // extra length
		Put16( central, 0 );   // comment length
		Put16( central, 0 );   // disk
		Put16( central, 0 );   // internal attributes
		Put32( central, 0 );   // external attributes
		Put32( central, out.size() );
		central += name;
		directory += central;
		count++;
		out += header;
		out += packed;
	}

	std::string Finish() {
		uint32_t start = out.size();
		out += directory;
		Put32( out, 0x06054b50 );
		Put16( out, 0 );
		Put16( out, 0 );
		Put16( out, count );
		Put16( out, count );
		Put32( out, directory.size() );
		Put32( out, start );
		Put16( out, 0 );
		return std::move( out );
	}

private:
	std::string out, directory;
	unsigned count = 0;

	static bool Deflate( const std::string& in, std::string& out ) {
		z_stream z = {};
		if ( deflateInit2( &z, Z_BEST_COMPRESSION, Z_DEFLATED, -MAX_WBITS, 8, Z_DEFAULT_STRATEGY ) != Z_OK ) {
			return false;
		}
		out.resize( deflateBound( &z, in.size() ) );
		z.next_in = reinterpret_cast<Bytef*>( const_cast<char*>( in.data() ) );
		z.avail_in = in.size();
		z.next_out = reinterpret_cast<Bytef*>( &out[ 0 ] );
		z.avail_out = out.size();
		int r = deflate( &z, Z_FINISH );
		out.resize( z.total_out );
		deflateEnd( &z );
		return r == Z_STREAM_END;
	}

	static void Header( std::string& h, unsigned method, uint32_t crc, uint32_t packed, uint32_t size,
	                    const std::string& name ) {
		time_t now = time( nullptr );
		tm t;
#ifdef _WIN32
		localtime_s( &t, &now );
#else
		localtime_r( &now, &t );
#endif
		Put32( h, 0x04034b50 );
		Put16( h, 20 );        // version needed
		Put16( h, 0 );         // flags
		Put16( h, method );
		Put16( h, ( t.tm_hour << 11 ) | ( t.tm_min << 5 ) | ( t.tm_sec / 2 ) );
		Put16( h, ( ( t.tm_year - 80 ) << 9 ) | ( ( t.tm_mon + 1 ) << 5 ) | t.tm_mday );
		Put32( h, crc );
		Put32( h, packed );
		Put32( h, size );
		Put16( h, name.size() );
		Put16( h, 0 );         // extra length
		h += name;
	}
};

// ---------------------------------------------------------------- packing

std::string ReadHome( const std::string& path, std::error_code& err ) {
	FS::File f = FS::HomePath::OpenRead( path, err );
	return err ? "" : f.ReadAll( err );
}

#ifdef _WIN32
// The engine keeps its log file open for writing and lets others only read it: a reader must let
// the writer go on (FILE_SHARE_WRITE), which FS::HomePath::OpenRead does not
std::string ReadLogFile( const std::string& logFile ) {
	std::string path = FS::Path::Build( FS::GetHomePath(), logFile );
	HANDLE h = CreateFileW( Str::UTF8To16( path ).c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
	                        nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr );
	if ( h == INVALID_HANDLE_VALUE ) {
		return Str::Format( "(could not read %s: Windows error %lu)\n", path, GetLastError() );
	}
	std::string data;
	char buffer[ 65536 ];
	DWORD n;
	while ( ReadFile( h, buffer, sizeof( buffer ), &n, nullptr ) && n > 0 ) {
		data.append( buffer, n );
	}
	CloseHandle( h );
	return data;
}
#else
std::string ReadLogFile( const std::string& logFile ) {
	std::error_code err;
	return ReadHome( logFile, err );
}
#endif

std::string LogText( const std::string& logFile ) {
	std::string log = ReadLogFile( logFile );
	if ( log.size() > MAX_LOG_BYTES ) {
		log = log.substr( 0, MAX_LOG_BYTES / 4 ) + "\n[...]\n" + log.substr( log.size() - MAX_LOG_BYTES * 3 / 4 );
	}
	return log;
}

std::string ShotPath( const std::string& stamp, const char* suffix ) {
	return Str::Format( "screenshots/" PRODUCT_NAME_LOWER "-issue-%s%s.png", stamp, suffix );
}

// the reports that the cgame has finished: pack them, or remove the cancelled ones
void PackReports( const std::string& system, const std::string& logFile, bool leftovers ) {
	std::vector<std::string> stamps;
	std::error_code err;
	for ( const std::string& name : FS::HomePath::ListFiles( "game/issues", err ) ) {
		if ( Str::IsSuffix( ".json", name ) ) {
			stamps.push_back( name.substr( 0, name.size() - 5 ) );
		}
	}
	for ( const std::string& stamp : stamps ) {
		const std::string json = "game/issues/" + stamp + ".json";
		const std::string plain = ShotPath( stamp, "" ), marked = ShotPath( stamp, "-marked" );
		std::string report = ReadHome( json, err );
		if ( err ) {
			continue;
		}
		bool cancelled = report.find( "\"cancelled\": true" ) != std::string::npos;
		// the cgame writes the report before it takes the marked screenshot: one without that
		// screenshot is still being made, unless it was left by a game that ended
		auto age = std::chrono::system_clock::now() - FS::HomePath::FileTimestamp( json, err );
		if ( !cancelled && !leftovers && !FS::HomePath::FileExists( marked ) && age < std::chrono::minutes( 1 ) ) {
			continue;
		}
		if ( !cancelled ) {
			ZipWriter zip;
			zip.Add( "issue.json", report, true );
			std::string shot = ReadHome( plain, err );
			if ( !err ) {
				zip.Add( "screenshot.png", shot, false );
			}
			shot = ReadHome( marked, err );
			if ( !err ) {
				zip.Add( "screenshot_marked.png", shot, false );
			}
			zip.Add( "daemon.log.txt", LogText( logFile ), true );
			zip.Add( "system.txt", system, true );
			const std::string out = "issues/issue-" + stamp + ".zip";
			std::string data = zip.Finish();
			FS::File f = FS::HomePath::OpenWrite( out + ".tmp", err );
			if ( !err ) {
				f.Write( data.data(), data.size(), err );
			}
			if ( !err ) {
				f.Close( err );
			}
			if ( !err ) {
				FS::HomePath::MoveFile( out, out + ".tmp", err );
			}
			if ( err ) {
				Message( Str::Format( "^1Could not write the issue report %s: %s", out, err.message() ) );
				continue;
			}
			Message( Str::Format( "Issue report saved: %s", out ) );
		}
		for ( const std::string& path : { plain, marked, json } ) {
			FS::HomePath::DeleteFile( path, err );
		}
	}
}

// ---------------------------------------------------------------- uploading

#ifdef _WIN32
std::mutex requestMutex;
HINTERNET currentRequest = nullptr;  // closed by the main thread to stop a transfer at the end

std::wstring Wide( const std::string& s ) {
	std::wstring w( s.size() + 1, L'\0' );
	int n = MultiByteToWideChar( CP_UTF8, 0, s.c_str(), -1, &w[ 0 ], w.size() );
	w.resize( n > 0 ? n - 1 : 0 );
	return w;
}

// the HTTP status, or -1
long Request( const char* method, const std::string& url, const std::string& body, std::string& error ) {
	std::wstring wurl = Wide( url );
	URL_COMPONENTS parts = {};
	parts.dwStructSize = sizeof( parts );
	wchar_t host[ 256 ], path[ 2048 ];
	parts.lpszHostName = host;
	parts.dwHostNameLength = ARRAY_LEN( host );
	parts.lpszUrlPath = path;
	parts.dwUrlPathLength = ARRAY_LEN( path );
	if ( !WinHttpCrackUrl( wurl.c_str(), 0, 0, &parts ) ) {
		error = "bad URL";
		return -1;
	}
	long status = -1;
	HINTERNET session = WinHttpOpen( L"" PRODUCT_NAME, WINHTTP_ACCESS_TYPE_DEFAULT_PROXY, WINHTTP_NO_PROXY_NAME,
	                                 WINHTTP_NO_PROXY_BYPASS, 0 );
	HINTERNET connection = session ? WinHttpConnect( session, host, parts.nPort, 0 ) : nullptr;
	HINTERNET request = connection ? WinHttpOpenRequest( connection, Wide( method ).c_str(), path, nullptr,
		WINHTTP_NO_REFERER, WINHTTP_DEFAULT_ACCEPT_TYPES, parts.nScheme == INTERNET_SCHEME_HTTPS ? WINHTTP_FLAG_SECURE : 0 )
		: nullptr;
	bool started = false;
	if ( request ) {
		WinHttpSetTimeouts( request, 15000, 15000, 120000, 120000 );
		std::lock_guard<std::mutex> lock( requestMutex );
		started = !abortTransfer;
		currentRequest = started ? request : nullptr;
	}
	if ( started ) {
		const wchar_t* headers = L"X-Requested-With: XMLHttpRequest\r\n";
		BOOL ok = WinHttpSendRequest( request, headers, DWORD( -1 ), const_cast<char*>( body.data() ), body.size(),
		                              body.size(), 0 )
			&& WinHttpReceiveResponse( request, nullptr );
		DWORD code = 0, size = sizeof( code );
		if ( ok && WinHttpQueryHeaders( request, WINHTTP_QUERY_STATUS_CODE | WINHTTP_QUERY_FLAG_NUMBER,
		                                WINHTTP_HEADER_NAME_BY_INDEX, &code, &size, WINHTTP_NO_HEADER_INDEX ) ) {
			status = code;
		} else {
			error = Str::Format( "WinHTTP error %lu", GetLastError() );
		}
	} else if ( error.empty() ) {
		error = abortTransfer ? "the game ends" : Str::Format( "WinHTTP error %lu", GetLastError() );
	}
	{
		std::lock_guard<std::mutex> lock( requestMutex );
		// AbortRequest closed it already when it is no longer the current one
		if ( request && ( !started || currentRequest == request ) ) {
			WinHttpCloseHandle( request );
		}
		currentRequest = nullptr;
	}
	if ( connection ) WinHttpCloseHandle( connection );
	if ( session ) WinHttpCloseHandle( session );
	return status;
}

void AbortRequest() {
	std::lock_guard<std::mutex> lock( requestMutex );
	if ( currentRequest ) {
		WinHttpCloseHandle( currentRequest );  // makes the waiting WinHTTP call fail
		currentRequest = nullptr;
	}
}
#else
// The libcurl of the Linux bundle comes from Debian and looks for the certificates where Debian has
// them: on other systems use theirs
const char* CertificateFile() {
	curl_version_info_data* info = curl_version_info( CURLVERSION_NOW );
	if ( info && info->cainfo && FS::RawPath::FileExists( info->cainfo ) ) {
		return nullptr;
	}
	for ( const char* path : { "/etc/ssl/certs/ca-certificates.crt", "/etc/pki/tls/certs/ca-bundle.crt",
	                           "/etc/ssl/ca-bundle.pem", "/etc/ssl/cert.pem", "/etc/pki/tls/cacert.pem" } ) {
		if ( FS::RawPath::FileExists( path ) ) {
			return path;
		}
	}
	return nullptr;
}

struct Body { const std::string* data; size_t at; };

size_t ReadBody( char* buffer, size_t size, size_t count, void* object ) {
	Body* body = static_cast<Body*>( object );
	size_t n = std::min( size * count, body->data->size() - body->at );
	memcpy( buffer, body->data->data() + body->at, n );
	body->at += n;
	return n;
}

size_t IgnoreBody( char*, size_t size, size_t count, void* ) {
	return size * count;
}

int Progress( void*, curl_off_t, curl_off_t, curl_off_t, curl_off_t ) {
	return abortTransfer ? 1 : 0;
}

long Request( const char* method, const std::string& url, const std::string& body, std::string& error ) {
	CURL* curl = curl_easy_init();
	if ( !curl ) {
		error = "curl_easy_init failed";
		return -1;
	}
	Body source = { &body, 0 };
	curl_slist* headers = curl_slist_append( nullptr, "X-Requested-With: XMLHttpRequest" );
	curl_easy_setopt( curl, CURLOPT_URL, url.c_str() );
	curl_easy_setopt( curl, CURLOPT_USERAGENT, PRODUCT_NAME "/" PRODUCT_VERSION );
	curl_easy_setopt( curl, CURLOPT_HTTPHEADER, headers );
	curl_easy_setopt( curl, CURLOPT_NOSIGNAL, 1L );
	curl_easy_setopt( curl, CURLOPT_CONNECTTIMEOUT, 15L );
	curl_easy_setopt( curl, CURLOPT_TIMEOUT, 300L );
	curl_easy_setopt( curl, CURLOPT_WRITEFUNCTION, IgnoreBody );
	curl_easy_setopt( curl, CURLOPT_NOPROGRESS, 0L );
	curl_easy_setopt( curl, CURLOPT_XFERINFOFUNCTION, Progress );
	if ( const char* certificates = CertificateFile() ) {
		curl_easy_setopt( curl, CURLOPT_CAINFO, certificates );
	}
	if ( !strcmp( method, "PUT" ) ) {
		curl_easy_setopt( curl, CURLOPT_UPLOAD, 1L );
		curl_easy_setopt( curl, CURLOPT_READFUNCTION, ReadBody );
		curl_easy_setopt( curl, CURLOPT_READDATA, &source );
		curl_easy_setopt( curl, CURLOPT_INFILESIZE_LARGE, curl_off_t( body.size() ) );
	} else {
		curl_easy_setopt( curl, CURLOPT_CUSTOMREQUEST, method );
	}
	long status = -1;
	CURLcode r = curl_easy_perform( curl );
	if ( r == CURLE_OK ) {
		curl_easy_getinfo( curl, CURLINFO_RESPONSE_CODE, &status );
	} else {
		error = curl_easy_strerror( r );
	}
	curl_slist_free_all( headers );
	curl_easy_cleanup( curl );
	return status;
}

void AbortRequest() {}  // the progress function sees abortTransfer
#endif

std::vector<std::string> UploadedList() {
	std::error_code err;
	std::string text = ReadHome( "issues/uploaded.txt", err );
	std::vector<std::string> names;
	size_t at = 0;
	while ( at < text.size() ) {
		size_t end = text.find( '\n', at );
		if ( end == std::string::npos ) end = text.size();
		std::string line = text.substr( at, end - at );
		if ( !line.empty() && line.back() == '\r' ) line.pop_back();
		if ( !line.empty() ) names.push_back( line );
		at = end + 1;
	}
	return names;
}

// when the server cannot be reached, the rest waits for the next try
void UploadReports( const std::string& base, const std::string& user ) {
	std::vector<std::string> uploaded = UploadedList(), pending;
	std::error_code err;
	for ( const std::string& name : FS::HomePath::ListFiles( "issues", err ) ) {
		if ( Str::IsPrefix( "issue-", name ) && Str::IsSuffix( ".zip", name )
		     && std::find( uploaded.begin(), uploaded.end(), name ) == uploaded.end() ) {
			pending.push_back( name );
		}
	}
	if ( pending.empty() ) {
		return;
	}
	std::sort( pending.begin(), pending.end() );
	const std::string folder = ( base.back() == '/' ? base : base + "/" ) + user + "/";
	std::string error;
	// 201: made, 405: there already
	long status = Request( "MKCOL", folder, "", error );
	if ( status != 201 && status != 405 ) {
		Message( Str::Format( "^3Could not upload the issue reports: %s; they are sent when the next one is made "
		                      "or the game starts again", status < 0 ? error : Str::Format( "HTTP %d", status ) ) );
		return;
	}
	for ( const std::string& name : pending ) {
		if ( abortTransfer ) {
			return;
		}
		std::string data = ReadHome( "issues/" + name, err );
		if ( err ) {
			continue;
		}
		status = Request( "PUT", folder + name, data, error );
		if ( status != 201 && status != 204 ) {
			Message( Str::Format( "^3Could not upload the issue report %s: %s", name,
			                      status < 0 ? error : Str::Format( "HTTP %d", status ) ) );
			return;
		}
		FS::File f = FS::HomePath::OpenAppend( "issues/uploaded.txt", err );
		if ( !err ) {
			f.Printf( "%s\n", name );
		}
		Message( Str::Format( "Issue report uploaded: %s/%s", user, name ) );
	}
}

void Work() {
	bool first = true;  // the first round, at the start, packs the reports of an earlier game
	std::unique_lock<std::mutex> lock( shared.mutex );
	while ( true ) {
		shared.wake.wait( lock, [] { return shared.work || shared.quit; } );
		if ( shared.quit ) {
			return;
		}
		shared.work = false;
		shared.busy = true;
		std::string user = shared.user, system = shared.system, logFile = shared.logFile, url = shared.url;
		bool leftovers = first;
		first = false;
		lock.unlock();
		PackReports( system, logFile, leftovers );
		if ( !url.empty() ) {
			UploadReports( url, user );
		}
		lock.lock();
		shared.busy = false;
		shared.wake.notify_all();
	}
}

void StartWork() {
	std::string user = UploadFolder(), system = SystemDescription(), logFile = Cvar::GetValue( "logs.logFile.filename" );
	Log::FlushLogFile();
	std::lock_guard<std::mutex> lock( shared.mutex );
	shared.url = issue_uploadURL.Get();
	shared.user = user;
	shared.system = system;
	shared.logFile = logFile;
	shared.work = true;
	shared.wake.notify_all();
}

class IssueReportCmd : public Cmd::StaticCmd {
public:
	IssueReportCmd() : StaticCmd( "issueReport", Cmd::CLIENT,
		"pack the issue report game/issues/<stamp>.json with its screenshots and the log, and upload it" ) {}

	void Run( const Cmd::Args& args ) const override {
		if ( args.Argc() != 2 ) {
			PrintUsage( args, "<stamp>" );
			return;
		}
		// the report's files are found by their names: StartWork packs every finished report
		for ( char c : args.Argv( 1 ) ) {
			if ( !Str::cisalnum( c ) && c != '-' ) {
				Print( "issueReport: bad stamp" );
				return;
			}
		}
		StartWork();
	}
};
IssueReportCmd issueReportRegistration;

}  // namespace

// The name of the user on the computer as a player name: without the characters that userinfo
// strings and color codes use, at most 32 bytes (games keep fewer than MAX_NAME_LENGTH, as Smokin'
// Guns' 36 of MAX_NETNAME), not cut inside a UTF-8 character
std::string CL_OSUserPlayerName() {
	std::string name;
	for ( unsigned char c : OSUserName() ) {
		if ( c >= 0x20 && c != 0x7f && c != '\\' && c != '"' && c != ';' && c != '^' ) {
			name += char( c );
		}
	}
	while ( !name.empty() && name.back() == ' ' ) {
		name.pop_back();
	}
	while ( !name.empty() && name.front() == ' ' ) {
		name.erase( 0, 1 );
	}
	const size_t maxBytes = 32;
	if ( name.size() > maxBytes ) {
		size_t end = maxBytes;
		while ( end > 0 && ( name[ end ] & 0xc0 ) == 0x80 ) {
			end--;
		}
		name.resize( end );
	}
	return name;
}

// Starts the worker once the renderer runs, so that system.txt has the graphics card: it packs and
// uploads at once what an earlier game left. Prints the worker's messages.
void CL_IssueFrame() {
	if ( !worker && cls.rendererStarted ) {
#ifndef _WIN32
		curl_global_init( CURL_GLOBAL_ALL );
#endif
		worker = new std::thread( Work );
		StartWork();
	}
	std::vector<std::string> messages;
	{
		std::lock_guard<std::mutex> lock( shared.mutex );
		messages.swap( shared.messages );
	}
	for ( const std::string& m : messages ) {
		issueLogger.Notice( "%s", m );
	}
}

// an upload that is under way gets a few seconds; the rest is uploaded the next time
void CL_IssueShutdown() {
	if ( !worker ) {
		return;
	}
	{
		std::unique_lock<std::mutex> lock( shared.mutex );
		shared.wake.wait_for( lock, std::chrono::seconds( 5 ), [] { return !shared.busy && !shared.work; } );
		shared.quit = true;
		shared.wake.notify_all();
	}
	abortTransfer = true;
	AbortRequest();
	worker->join();
	CL_IssueFrame();
}
