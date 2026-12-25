#include "LauncherHttp.h"
#include "LauncherUtil.h"

#include <curl/curl.h>
#include "json/json.h"

#include <psp2/sysmodule.h>
#include <psp2/net/net.h>
#include <psp2/net/netctl.h>
#include <psp2/io/fcntl.h>
#include <psp2/kernel/threadmgr.h>

#include <cstdio>
#include <cstdlib>
#include <cstring>

namespace
{
	/* 0 = not initialised, 1 = ready, -1 = failed. */
	int g_iState = 0;
	std::string g_sError;

	/* sceNetInit needs its memory to outlive the session. */
	const SceSize kNetPoolSize = 1024 * 1024;
	char *g_pNetMemory = NULL;

	bool g_bCurlInit = false;

	std::string HexError( int iRet )
	{
		char szBuf[32];
		snprintf( szBuf, sizeof(szBuf), "0x%08X", (unsigned)iRet );
		return szBuf;
	}

	bool FileExists( const std::string &sPath )
	{
		const SceUID fd = sceIoOpen( sPath.c_str(), SCE_O_RDONLY, 0 );
		if( fd < 0 )
			return false;
		sceIoClose( fd );
		return true;
	}

	std::string PickCaBundle()
	{
		const std::string sUser = LauncherUtil::DataPath( "cacert.pem" );
		if( FileExists( sUser ) )
			return sUser;
		if( FileExists( "app0:/cacert.pem" ) )
			return "app0:/cacert.pem";
		return std::string();
	}

	struct Sink
	{
		std::string *pStr;      /* set for GetToString */
		SceUID iFd;             /* set for GetToFile */
		LauncherHttp::ProgressFn pfn;
		void *pUser;
		long long iDone;
		long long iTotal;
		bool bCancel;
		bool bWriteError;
	};

	/* The full catalogue (packs-all.json) is a few megabytes; 8 MB leaves room
	 * for the list to grow without failing the transfer. */
	const size_t kMaxStringBody = 8 * 1024 * 1024;

	size_t WriteToString( char *pData, size_t iSize, size_t iCount, void *pUser )
	{
		Sink *pSink = (Sink *)pUser;
		const size_t iLen = iSize * iCount;
		if( pSink->pStr->size() + iLen > kMaxStringBody )
			return 0;
		pSink->pStr->append( pData, iLen );
		return iLen;
	}

	size_t WriteToFile( char *pData, size_t iSize, size_t iCount, void *pUser )
	{
		Sink *pSink = (Sink *)pUser;
		const size_t iLen = iSize * iCount;
		if( iLen == 0 )
			return 0;
		if( sceIoWrite( pSink->iFd, pData, (SceSize)iLen ) != (int)iLen )
		{
			pSink->bWriteError = true;
			return 0;
		}
		pSink->iDone += (long long)iLen;
		if( pSink->pfn != NULL && !pSink->pfn( pSink->pUser, pSink->iDone, pSink->iTotal ) )
		{
			pSink->bCancel = true;
			return 0;
		}
		return iLen;
	}

	int OnProgress( void *pUser, curl_off_t iDlTotal, curl_off_t iDlNow,
		curl_off_t, curl_off_t )
	{
		Sink *pSink = (Sink *)pUser;
		if( pSink->pfn == NULL )
			return 0;
		if( iDlTotal > 0 )
			pSink->iTotal = (long long)iDlTotal;
		if( !pSink->pfn( pSink->pUser, (long long)iDlNow, pSink->iTotal ) )
		{
			/* The transfer has to be reported as cancelled, not as a generic
			 * aborted callback, so the installer does not try a mirror. */
			pSink->bCancel = true;
			return 1;
		}
		return 0;
	}

	size_t DohWrite( char *pData, size_t iSize, size_t iCount, void *pUser )
	{
		std::string *pStr = (std::string *)pUser;
		const size_t iLen = iSize * iCount;
		if( pStr->size() + iLen > 64 * 1024 )
			return 0;
		pStr->append( pData, iLen );
		return iLen;
	}

	bool SplitUrlHost( const std::string &sUrl, std::string &sHost, int &iPort )
	{
		const size_t iScheme = sUrl.find( "://" );
		if( iScheme == std::string::npos )
			return false;
		const bool bHttps = LauncherUtil::Lower( sUrl.substr( 0, iScheme ) ) == "https";
		iPort = bHttps ? 443 : 80;
		const size_t iStart = iScheme + 3;
		const size_t iEnd = sUrl.find_first_of( "/?#", iStart );
		std::string sAuthority = sUrl.substr( iStart,
			iEnd == std::string::npos ? std::string::npos : iEnd - iStart );
		const size_t iAt = sAuthority.find_last_of( '@' );
		if( iAt != std::string::npos )
			sAuthority = sAuthority.substr( iAt + 1 );
		const size_t iColon = sAuthority.find_last_of( ':' );
		if( iColon != std::string::npos )
		{
			sHost = sAuthority.substr( 0, iColon );
			iPort = atoi( sAuthority.substr( iColon + 1 ).c_str() );
		}
		else
		{
			sHost = sAuthority;
		}
		return !sHost.empty() && iPort > 0 && sHost.find( ':' ) == std::string::npos;
	}

	bool IsIpv4( const std::string &sIp )
	{
		int iParts = 0;
		int iValue = 0;
		bool bDigits = false;
		for( size_t i = 0; i <= sIp.size(); ++i )
		{
			const char c = i < sIp.size() ? sIp[i] : '.';
			if( c >= '0' && c <= '9' )
			{
				iValue = iValue * 10 + ( c - '0' );
				bDigits = true;
				if( iValue > 255 )
					return false;
			}
			else if( c == '.' )
			{
				if( !bDigits )
					return false;
				++iParts;
				iValue = 0;
				bDigits = false;
			}
			else
			{
				return false;
			}
		}
		return iParts == 4;
	}

	/* Some networks answer gitHub fine yet refuse to resolve other names (the
	 * pack mirror being the usual victim). When the system resolver gives up,
	 * ask a DNS-over-HTTPS endpoint for an A record and pin it with
	 * CURLOPT_RESOLVE so TLS still verifies the original hostname. */
	bool ResolveViaDoh( const std::string &sHost, bool bVerify, std::string &sIp )
	{
		static const char *kEndpoints[] = {
			"https://cloudflare-dns.com/dns-query?name=",
			"https://dns.google/resolve?name=",
		};
		for( size_t iEndpoint = 0; iEndpoint < sizeof(kEndpoints) / sizeof(kEndpoints[0]); ++iEndpoint )
		{
			const std::string sUrl = std::string( kEndpoints[iEndpoint] ) + sHost + "&type=A";
			CURL *pHandle = curl_easy_init();
			if( pHandle == NULL )
				return false;
			std::string sBody;
			struct curl_slist *pHeaders = NULL;
			pHeaders = curl_slist_append( pHeaders, "Accept: application/dns-json" );
			curl_easy_setopt( pHandle, CURLOPT_URL, sUrl.c_str() );
			curl_easy_setopt( pHandle, CURLOPT_USERAGENT, "StepMania5-Vita/1.0" );
			curl_easy_setopt( pHandle, CURLOPT_HTTPHEADER, pHeaders );
			curl_easy_setopt( pHandle, CURLOPT_FOLLOWLOCATION, 1L );
			curl_easy_setopt( pHandle, CURLOPT_CONNECTTIMEOUT, 6L );
			curl_easy_setopt( pHandle, CURLOPT_TIMEOUT, 10L );
			curl_easy_setopt( pHandle, CURLOPT_NOSIGNAL, 1L );
			curl_easy_setopt( pHandle, CURLOPT_WRITEFUNCTION, DohWrite );
			curl_easy_setopt( pHandle, CURLOPT_WRITEDATA, &sBody );
			curl_easy_setopt( pHandle, CURLOPT_SSL_VERIFYPEER, bVerify ? 1L : 0L );
			curl_easy_setopt( pHandle, CURLOPT_SSL_VERIFYHOST, bVerify ? 2L : 0L );
			const std::string sCa = bVerify ? PickCaBundle() : std::string();
			if( !sCa.empty() )
				curl_easy_setopt( pHandle, CURLOPT_CAINFO, sCa.c_str() );
			const CURLcode rc = curl_easy_perform( pHandle );
			curl_slist_free_all( pHeaders );
			curl_easy_cleanup( pHandle );
			if( rc != CURLE_OK || sBody.empty() )
				continue;

			Json::Value root;
			Json::Reader reader;
			if( !reader.parse( sBody, root ) || !root.isObject() )
				continue;
			const Json::Value &vAnswers = root["Answer"];
			if( !vAnswers.isArray() )
				continue;
			for( unsigned i = 0; i < (unsigned)vAnswers.size(); ++i )
			{
				const Json::Value &answer = vAnswers[i];
				if( answer.get( "type", 0 ).asInt() != 1 )
					continue;
				const std::string sData = answer.get( "data", "" ).asString();
				if( IsIpv4( sData ) )
				{
					sIp = sData;
					LauncherUtil::Log( "http: DoH resolved %s to %s", sHost.c_str(), sIp.c_str() );
					return true;
				}
			}
		}
		LauncherUtil::Log( "http: DoH could not resolve %s", sHost.c_str() );
		return false;
	}

	/* Returns 0 on success, 1 when the request failed for another reason and 2
	 * when TLS verification is the suspect. iAttempt > 0 forces a fresh TCP
	 * connection so a retry does not land on the same broken socket. A
	 * non-empty sResolve pins the host to an IP ("host:port:ip"). */
	int RunTransfer( const std::string &sUrl, Sink &sink, bool bVerify, std::string &sError,
		int iAttempt = 0, int *piCurlCode = NULL,
		const std::string &sResolve = std::string() )
	{
		CURL *pHandle = curl_easy_init();
		if( pHandle == NULL )
		{
			sError = "curl_easy_init failed";
			return 1;
		}

		char szCurlError[CURL_ERROR_SIZE];
		memset( szCurlError, 0, sizeof(szCurlError) );

		const std::string sCa = bVerify ? PickCaBundle() : std::string();

		curl_easy_setopt( pHandle, CURLOPT_URL, sUrl.c_str() );
		curl_easy_setopt( pHandle, CURLOPT_USERAGENT, "StepMania5-Vita/1.0" );
		curl_easy_setopt( pHandle, CURLOPT_FOLLOWLOCATION, 1L );
		curl_easy_setopt( pHandle, CURLOPT_MAXREDIRS, 8L );
		curl_easy_setopt( pHandle, CURLOPT_CONNECTTIMEOUT, 20L );
		curl_easy_setopt( pHandle, CURLOPT_LOW_SPEED_LIMIT, 1024L );
		curl_easy_setopt( pHandle, CURLOPT_LOW_SPEED_TIME, 30L );
		curl_easy_setopt( pHandle, CURLOPT_NOSIGNAL, 1L );
		curl_easy_setopt( pHandle, CURLOPT_ERRORBUFFER, szCurlError );
		if( iAttempt > 0 )
		{
			curl_easy_setopt( pHandle, CURLOPT_FRESH_CONNECT, 1L );
			curl_easy_setopt( pHandle, CURLOPT_FORBID_REUSE, 1L );
		}
		struct curl_slist *pResolve = NULL;
		if( !sResolve.empty() )
		{
			pResolve = curl_slist_append( pResolve, sResolve.c_str() );
			curl_easy_setopt( pHandle, CURLOPT_RESOLVE, pResolve );
		}
		curl_easy_setopt( pHandle, CURLOPT_WRITEFUNCTION,
			sink.pStr != NULL ? WriteToString : WriteToFile );
		curl_easy_setopt( pHandle, CURLOPT_WRITEDATA, &sink );
		curl_easy_setopt( pHandle, CURLOPT_XFERINFOFUNCTION, OnProgress );
		curl_easy_setopt( pHandle, CURLOPT_XFERINFODATA, &sink );
		curl_easy_setopt( pHandle, CURLOPT_NOPROGRESS, 0L );
		curl_easy_setopt( pHandle, CURLOPT_SSL_VERIFYPEER, bVerify ? 1L : 0L );
		curl_easy_setopt( pHandle, CURLOPT_SSL_VERIFYHOST, bVerify ? 2L : 0L );
		if( !sCa.empty() )
			curl_easy_setopt( pHandle, CURLOPT_CAINFO, sCa.c_str() );

		LauncherUtil::Log( "http: GET %s (verify %d%s%s)", sUrl.c_str(), bVerify ? 1 : 0,
			sCa.empty() ? "" : ", ca ", sCa.c_str() );

		const CURLcode rc = curl_easy_perform( pHandle );
		long iCode = 0;
		curl_easy_getinfo( pHandle, CURLINFO_RESPONSE_CODE, &iCode );
		curl_slist_free_all( pResolve );
		curl_easy_cleanup( pHandle );
		if( piCurlCode != NULL )
			*piCurlCode = (int)rc;

		if( sink.bCancel )
		{
			sError = "cancelled";
			return 1;
		}
		if( rc == CURLE_OK && iCode == 200 )
			return 0;

		if( rc != CURLE_OK )
		{
			char szBuf[160];
			snprintf( szBuf, sizeof(szBuf), "HTTP error %d (%s)", (int)rc,
				curl_easy_strerror( rc ) );
			sError = szBuf;
			if( szCurlError[0] != '\0' )
			{
				sError += ": ";
				sError += szCurlError;
			}
			LauncherUtil::Log( "http: transfer failed, %s", sError.c_str() );

			switch( rc )
			{
			case CURLE_PEER_FAILED_VERIFICATION:
			case CURLE_SSL_CONNECT_ERROR:
			case CURLE_SSL_CERTPROBLEM:
			case CURLE_SSL_CIPHER:
			case CURLE_USE_SSL_FAILED:
				return 2;
			default:
				return 1;
			}
		}

		char szBuf[64];
		snprintf( szBuf, sizeof(szBuf), "HTTP %ld", iCode );
		sError = szBuf;
		LauncherUtil::Log( "http: status %ld", iCode );
		return 1;
	}

	void ResetSink( Sink &sink )
	{
		sink.iDone = 0;
		sink.bCancel = false;
		sink.bWriteError = false;
	}

	/* Transfer errors that usually clear up on a second attempt over a new
	 * connection: 7 connect, 18 partial file, 26 read error, 28 timeout,
	 * 35 TLS handshake, 52 empty reply, 55 send, 56 receive. Error 26 in
	 * particular shows up on the Vita when the TLS layer reads a truncated
	 * record from the socket; the same URL almost always succeeds again. */
	bool IsTransient( int iCurl )
	{
		switch( iCurl )
		{
		case 7: case 18: case 26: case 28: case 35:
		case 52: case 55: case 56:
			return true;
		default:
			return false;
		}
	}

	void RetryPause( int iAttempt )
	{
		sceKernelDelayThread( (SceUInt)( ( iAttempt + 1 ) * 350 * 1000 ) );
	}
}

bool LauncherHttp::EnsureInit( std::string &sError )
{
	if( g_iState == 1 )
		return true;
	if( g_iState == -1 )
	{
		sError = g_sError;
		return false;
	}

	int iRet = sceSysmoduleLoadModule( SCE_SYSMODULE_NET );
	if( iRet < 0 && iRet != (int)0x8002D080 )
	{
		g_sError = "sceSysmoduleLoadModule(NET) failed (" + HexError( iRet ) + ")";
		g_iState = -1;
		sError = g_sError;
		return false;
	}

	if( g_pNetMemory == NULL )
		g_pNetMemory = new char[kNetPoolSize];
	if( g_pNetMemory == NULL )
	{
		g_sError = "out of memory for the network pool";
		g_iState = -1;
		sError = g_sError;
		return false;
	}

	SceNetInitParam param;
	memset( &param, 0, sizeof(param) );
	param.memory = g_pNetMemory;
	param.size = (int)kNetPoolSize;
	iRet = sceNetInit( &param );
	if( iRet < 0 && iRet != (int)0x80410201 )
	{
		g_sError = "sceNetInit failed (" + HexError( iRet ) + ")";
		g_iState = -1;
		sError = g_sError;
		return false;
	}

	iRet = sceNetCtlInit();
	LauncherUtil::Log( "http: net ready (netctl %s)", HexError( iRet ).c_str() );

	const CURLcode rc = curl_global_init( CURL_GLOBAL_DEFAULT );
	if( rc != CURLE_OK )
	{
		g_sError = std::string( "curl_global_init failed (" ) + curl_easy_strerror( rc ) + ")";
		g_iState = -1;
		sError = g_sError;
		return false;
	}
	g_bCurlInit = true;

	LauncherUtil::Log( "http: curl %s, ca bundle '%s'", curl_version_info( CURLVERSION_NOW )->version,
		PickCaBundle().c_str() );

	g_iState = 1;
	return true;
}

void LauncherHttp::Shutdown()
{
	if( g_iState != 1 )
		return;

	if( g_bCurlInit )
	{
		curl_global_cleanup();
		g_bCurlInit = false;
	}

	sceNetCtlTerm();
	sceNetTerm();

	/* Give the RAM back before the game starts. */
	delete[] g_pNetMemory;
	g_pNetMemory = NULL;

	g_iState = 0;
	LauncherUtil::Log( "http: stack released" );
}

bool LauncherHttp::GetToString( const std::string &sUrl, std::string &sOut, std::string &sError )
{
	if( !EnsureInit( sError ) )
		return false;

	Sink sink;
	memset( &sink, 0, sizeof(sink) );
	sink.pStr = &sOut;
	sink.iFd = -1;
	sink.iTotal = -1;

	sOut.clear();
	bool bVerify = true;
	int iRes = 1;
	int iCurl = 0;
	int iAttempt = 0;
	std::string sResolve;
	for( ;; )
	{
		ResetSink( sink );
		iRes = RunTransfer( sUrl, sink, bVerify, sError, iAttempt, &iCurl, sResolve );
		if( iRes == 0 )
			break;
		if( iRes == 2 && bVerify )
		{
			LauncherUtil::Log( "http: retrying without certificate verification" );
			bVerify = false;
			continue;
		}
		if( iRes == 1 && iCurl == 6 && sResolve.empty() )
		{
			std::string sHost, sIp;
			int iPort = 0;
			if( SplitUrlHost( sUrl, sHost, iPort ) && ResolveViaDoh( sHost, bVerify, sIp ) )
			{
				char szPin[512];
				snprintf( szPin, sizeof(szPin), "%s:%d:%s", sHost.c_str(), iPort, sIp.c_str() );
				sResolve = szPin;
				continue;
			}
		}
		if( iRes == 1 && IsTransient( iCurl ) && iAttempt < 2 )
		{
			LauncherUtil::Log( "http: retry %d/2 after curl error %d", iAttempt + 1, iCurl );
			RetryPause( iAttempt );
			++iAttempt;
			continue;
		}
		break;
	}

	if( iRes != 0 )
		return false;
	if( sOut.empty() )
	{
		sError = "empty response";
		return false;
	}
	LauncherUtil::Log( "http: %s -> %d bytes", sUrl.c_str(), (int)sOut.size() );
	return true;
}

bool LauncherHttp::GetToFile( const std::string &sUrl, const std::string &sFile,
	ProgressFn pfnProgress, void *pUser, std::string &sError, long long iTotalHint )
{
	if( !EnsureInit( sError ) )
		return false;

	LauncherUtil::Mkdirs( sFile.substr( 0, sFile.find_last_of( '/' ) ) );

	auto openTarget = [&]() -> SceUID {
		return sceIoOpen( sFile.c_str(), SCE_O_WRONLY | SCE_O_CREAT | SCE_O_TRUNC, 0666 );
	};

	Sink sink;
	memset( &sink, 0, sizeof(sink) );
	sink.pStr = NULL;
	sink.pfn = pfnProgress;
	sink.pUser = pUser;
	sink.iTotal = iTotalHint;

	SceUID fd = openTarget();
	if( fd < 0 )
	{
		sError = "cannot create " + sFile;
		return false;
	}
	sink.iFd = fd;

	bool bVerify = true;
	int iRes = 1;
	int iCurl = 0;
	int iAttempt = 0;
	std::string sResolve;
	for( ;; )
	{
		if( iAttempt > 0 )
		{
			/* A retry starts from an empty file, otherwise the new body is
			 * appended to the broken one. */
			sceIoClose( fd );
			fd = openTarget();
			if( fd < 0 )
			{
				sError = "cannot create " + sFile;
				return false;
			}
		}
		sink.iFd = fd;
		sink.iTotal = iTotalHint;
		ResetSink( sink );
		iRes = RunTransfer( sUrl, sink, bVerify, sError, iAttempt, &iCurl, sResolve );
		if( iRes == 0 )
			break;
		if( iRes == 2 && bVerify )
		{
			LauncherUtil::Log( "http: retrying without certificate verification" );
			bVerify = false;
			++iAttempt;
			continue;
		}
		if( iRes == 1 && iCurl == 6 && sResolve.empty() )
		{
			std::string sHost, sIp;
			int iPort = 0;
			if( SplitUrlHost( sUrl, sHost, iPort ) && ResolveViaDoh( sHost, bVerify, sIp ) )
			{
				char szPin[512];
				snprintf( szPin, sizeof(szPin), "%s:%d:%s", sHost.c_str(), iPort, sIp.c_str() );
				sResolve = szPin;
				continue;
			}
		}
		if( iRes == 1 && IsTransient( iCurl ) && iAttempt < 2 )
		{
			LauncherUtil::Log( "http: retry %d/2 after curl error %d", iAttempt + 1, iCurl );
			RetryPause( iAttempt );
			++iAttempt;
			continue;
		}
		break;
	}

	sceIoClose( fd );

	if( iRes != 0 || sink.bWriteError )
	{
		if( sink.bWriteError )
			sError = "write failed (disk full?)";
		sceIoRemove( sFile.c_str() );
		if( iRes == 0 )
			return false;
		return false;
	}
	if( sink.iDone == 0 )
	{
		sceIoRemove( sFile.c_str() );
		sError = "empty response body";
		return false;
	}

	LauncherUtil::Log( "http: %s -> %s (%lld bytes)", sUrl.c_str(), sFile.c_str(), sink.iDone );
	return true;
}
