// Check in with the master servers (protocol of NWN2-Server-List/nwn2-master-server)
//  server -> master : "BMST" + game port, every minute
//  master -> server : "BMSR", then "BMRQ" + 8 bytes token
//  server -> master : "BMRP" + token + game port + key/value pairs (only if MasterExtraMetadata is set)
// Without reflector, everything is done by the thread, with its own socket.
// With reflector, we have to go through the default gateway with the game socket, so the answers
// are received by the game thread, which only queue them for our thread.
// The master list is only used by our thread, the ini is read again when it is modified.

#define _WINSOCK_DEPRECATED_NO_WARNINGS
#define _CRT_SECURE_NO_WARNINGS

#include <winsock2.h>
#include <windows.h>
#include <winhttp.h>
#include "MasterCheckIn.h"
#include "Reflector.h"
#include "..\..\misc\ini.h"
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <sstream>
#include <share.h>
#include <unordered_map>
#include <vector>

#define MASTER_DEFAULT_PORT		6121
#define TOKEN_SIZE				8
#define CHECKIN_PERIOD			60000
#define RESOLVE_PERIOD			1800000
#define RESOLVE_RETRY			60000
#define INI_CHECK_PERIOD		10000
#define REPLY_QUEUE_SIZE		32
#define REPLY_DATA_SIZE			(4 + TOKEN_SIZE)

#define LIST_PERIOD				3600000
#define LIST_RETRY				300000
#define LIST_MAX_SIZE			8192
#define LIST_MAX_MASTERS		16
#define MAX_METADATA			32
#define LIST_DEFAULT_URL		"https://raw.githubusercontent.com/NWN2-Server-List/nwn2-master-server/main/data/masters.txt"


struct MasterServer
{
	std::string sName;
	u_short uPort;
	ULONG uIp;					//Network order, 0 while not resolved
	ULONG uNextResolve;
	bool bSent;
	bool bReported;
	bool bWasAnswering;
	bool bWasResolved;
	bool bAnswered;
	bool bTokenPending;
	char cToken[TOKEN_SIZE];
};

struct MasterReply
{
	sockaddr_in from;
	int iLen;
	char cData[REPLY_DATA_SIZE];
};

std::vector<MasterServer> g_masters;

//Reflector mode : filled by the game thread, emptied by our thread
MasterReply g_replies[REPLY_QUEUE_SIZE];
volatile LONG g_iReplyWrite = 0;
volatile LONG g_iReplyRead = 0;

std::string g_sIniFile;
FILETIME g_iniTime = {};
std::string g_sIniHosts;
std::string g_sListUrl;			//Empty : don't download the list
std::string g_sListHosts;		//Last list downloaded
std::string g_sCacheFile;		//Copy of it, for the next start
ULONG g_uNextDownload = 0;
bool g_bListFailed = false;
std::unordered_map<std::string, std::string> g_metadata;
u_short g_uIniPort = 0;			//MasterNWN2ServerPort, 0 if not set
volatile LONG g_iGameReady = 0;		//Set by the game thread, after the 2 values below
u_short g_uGamePort = 0;			//Port the game listens on, 0 if it has none
bool g_bGamePublic = false;
bool g_bMasterReflector = false;
volatile SOCKET g_masterSocket = INVALID_SOCKET;
HANDLE g_hMasterStop = NULL;
FILE* g_MasterLogFile = NULL;		//Only used by our thread, the plugin logger is not thread safe

static void MasterLog(const char* cText, const std::string& sName)
{
	if (g_MasterLogFile == NULL)
		return;

	fprintf(g_MasterLogFile, "* %s: %s\n", sName.c_str(), cText);
	fflush(g_MasterLogFile);
}

//"host[:port]" separated by ','
static std::vector<MasterServer> ParseMasters(const std::string& sHosts)
{
	std::vector<MasterServer> masters;

	size_t iStart = 0;
	while (iStart < sHosts.size())
	{
		size_t iEnd = sHosts.find(',', iStart);
		if (iEnd == std::string::npos)
			iEnd = sHosts.size();

		std::string sHost = sHosts.substr(iStart, iEnd - iStart);
		iStart = iEnd + 1;

		size_t iFirst = sHost.find_first_not_of(" \t");
		if (iFirst == std::string::npos)
			continue;
		sHost = sHost.substr(iFirst, sHost.find_last_not_of(" \t") - iFirst + 1);

		MasterServer master = {};
		master.uPort = MASTER_DEFAULT_PORT;

		size_t iColon = sHost.find(':');
		if (iColon != std::string::npos)
		{
			int iPort = atoi(sHost.c_str() + iColon + 1);
			if (iPort > 0 && iPort < 65536)
				master.uPort = (u_short)iPort;
			sHost.resize(iColon);
		}

		if (sHost.empty())
			continue;

		master.sName = sHost;
		masters.push_back(master);
	}

	return masters;
}

//The downloaded list replace the ini one
static void ApplyMasterList()
{
	std::vector<MasterServer> masters = ParseMasters(g_sListHosts.empty() ? g_sIniHosts : g_sListHosts);

	//Keep what we know about the masters which are still there
	for (auto& master : masters)
	{
		for (const auto& old : g_masters)
		{
			if (old.sName == master.sName && old.uPort == master.uPort)
				master = old;
		}
	}
	g_masters = masters;

	if (g_masters.empty())
		MasterLog("no master server, the server is not announced", g_sIniFile);
}

static bool Download(const std::string& sUrl, std::string& sBody)
{
	std::wstring wUrl(sUrl.begin(), sUrl.end());

	wchar_t wHost[256];
	wchar_t wPath[1024];
	URL_COMPONENTS url = {};
	url.dwStructSize = sizeof(url);
	url.lpszHostName = wHost;
	url.dwHostNameLength = 256;
	url.lpszUrlPath = wPath;
	url.dwUrlPathLength = 1024;

	if (!WinHttpCrackUrl(wUrl.c_str(), 0, 0, &url))
		return false;

	HINTERNET hSession = WinHttpOpen(L"xp_bugfix", WINHTTP_ACCESS_TYPE_DEFAULT_PROXY, WINHTTP_NO_PROXY_NAME, WINHTTP_NO_PROXY_BYPASS, 0);
	if (hSession == NULL)
		return false;

	//Older Windows don't use TLS 1.2 by default
	DWORD uProtocols = WINHTTP_FLAG_SECURE_PROTOCOL_TLS1_2;
	WinHttpSetOption(hSession, WINHTTP_OPTION_SECURE_PROTOCOLS, &uProtocols, sizeof(uProtocols));
	WinHttpSetTimeouts(hSession, 5000, 5000, 5000, 5000);

	bool bOk = false;
	HINTERNET hConnect = WinHttpConnect(hSession, wHost, url.nPort, 0);
	HINTERNET hRequest = NULL;

	if (hConnect != NULL)
		hRequest = WinHttpOpenRequest(hConnect, L"GET", wPath, NULL, WINHTTP_NO_REFERER, WINHTTP_DEFAULT_ACCEPT_TYPES,
			url.nScheme == INTERNET_SCHEME_HTTPS ? WINHTTP_FLAG_SECURE : 0);

	if (hRequest != NULL && WinHttpSendRequest(hRequest, WINHTTP_NO_ADDITIONAL_HEADERS, 0, WINHTTP_NO_REQUEST_DATA, 0, 0, 0)
		&& WinHttpReceiveResponse(hRequest, NULL))
	{
		DWORD uStatus = 0;
		DWORD uSize = sizeof(uStatus);
		WinHttpQueryHeaders(hRequest, WINHTTP_QUERY_STATUS_CODE | WINHTTP_QUERY_FLAG_NUMBER, WINHTTP_HEADER_NAME_BY_INDEX,
			&uStatus, &uSize, WINHTTP_NO_HEADER_INDEX);

		if (uStatus == 200)
		{
			char cBuffer[1024];
			DWORD uRead = 0;

			bOk = true;
			while (sBody.size() < LIST_MAX_SIZE)
			{
				if (!WinHttpReadData(hRequest, cBuffer, sizeof(cBuffer), &uRead))
				{
					bOk = false;
					break;
				}
				if (uRead == 0)
					break;

				sBody.append(cBuffer, uRead);
			}

			//Truncated data is not valid data
			if (sBody.size() >= LIST_MAX_SIZE)
				bOk = false;
		}
	}

	if (hRequest != NULL)
		WinHttpCloseHandle(hRequest);
	if (hConnect != NULL)
		WinHttpCloseHandle(hConnect);
	WinHttpCloseHandle(hSession);

	return bOk;
}

//One host by line, '#' start a comment
static std::string ListToHosts(const std::string& sBody)
{
	std::string sHosts;
	int iCount = 0;

	size_t iStart = 0;
	while (iStart < sBody.size() && iCount < LIST_MAX_MASTERS)
	{
		size_t iEnd = sBody.find('\n', iStart);
		if (iEnd == std::string::npos)
			iEnd = sBody.size();

		std::string sLine = sBody.substr(iStart, iEnd - iStart);
		iStart = iEnd + 1;

		sLine = sLine.substr(0, sLine.find('#'));

		size_t iFirst = sLine.find_first_not_of(" \t\r");
		if (iFirst == std::string::npos)
			continue;

		sHosts += sLine.substr(iFirst, sLine.find_last_not_of(" \t\r") - iFirst + 1);
		sHosts += ',';
		iCount++;
	}

	return sHosts;
}

//The first line keep the url, to not use the list of another one
static void SaveListCache()
{
	std::ofstream file(g_sCacheFile.c_str());
	file << "# " << g_sListUrl << "\n";

	for (char c : g_sListHosts)
		file << (c == ',' ? '\n' : c);
}

static std::string LoadListCache()
{
	std::ifstream file(g_sCacheFile.c_str());

	std::string sUrl;
	if (!std::getline(file, sUrl) || sUrl != "# " + g_sListUrl)
		return std::string();

	std::ostringstream body;
	body << file.rdbuf();

	return ListToHosts(body.str());
}

static void DownloadMasterList()
{
	if (g_sListUrl.empty() || (LONG)(GetTickCount() - g_uNextDownload) < 0)
		return;

	std::string sBody;
	std::string sHosts;
	if (Download(g_sListUrl, sBody))
		sHosts = ListToHosts(sBody);

	//On failure, we keep the last one
	if (sHosts.empty())
	{
		if (!g_bListFailed)
			MasterLog("can't read the master list", g_sListUrl);
		g_bListFailed = true;
		g_uNextDownload = GetTickCount() + LIST_RETRY;
		return;
	}

	g_bListFailed = false;
	g_uNextDownload = GetTickCount() + LIST_PERIOD;

	if (sHosts != g_sListHosts)
	{
		MasterLog(sHosts.c_str(), "master list");
		g_sListHosts = sHosts;
		SaveListCache();
		ApplyMasterList();
	}
}

//MasterExtraMetadata.0 = key=value, the numbers must be consecutive from 0
static void ReadMetadata(const SimpleIniConfig& config)
{
	g_metadata.clear();

	for (int i = 0; i < MAX_METADATA; i++)
	{
		std::string sLine;
		if (!config.Read("MasterExtraMetadata." + std::to_string(i), &sLine, std::string{}))
			break;

		size_t iEqual = sLine.find('=');
		if (iEqual == std::string::npos)
		{
			MasterLog("MasterExtraMetadata without '=', ignored", sLine);
			continue;
		}

		std::string sKey = sLine.substr(0, iEqual);
		std::string sValue = sLine.substr(iEqual + 1);

		sKey.resize(sKey.find_last_not_of(" \t") + 1);
		sValue.erase(0, sValue.find_first_not_of(" \t"));

		if (!sKey.empty() && !sValue.empty())
			g_metadata[sKey] = sValue;
	}
}

static void ReadSettings()
{
	WIN32_FILE_ATTRIBUTE_DATA fileData;
	if (!GetFileAttributesExA(g_sIniFile.c_str(), GetFileExInfoStandard, &fileData))
		return;

	//Not modified
	if (CompareFileTime(&fileData.ftLastWriteTime, &g_iniTime) == 0)
		return;
	g_iniTime = fileData.ftLastWriteTime;

	SimpleIniConfig config(g_sIniFile);

	ReadMetadata(config);

	config.Read("MasterServerHosts", &g_sIniHosts, std::string{});

	bool bUseList = false;
	config.Read("MasterListDownload", &bUseList, false);

	std::string sUrl;
	if (bUseList)
	{
		config.Read("MasterListUrl", &sUrl, std::string{});
		if (sUrl.empty())
			sUrl = LIST_DEFAULT_URL;
	}

	if (sUrl != g_sListUrl)
	{
		g_sListUrl = sUrl;
		g_sListHosts = sUrl.empty() ? std::string() : LoadListCache();
		g_bListFailed = false;
		g_uNextDownload = GetTickCount();
	}

	//The port to announce, if it is not the one the game listens on
	int iPort = 0;
	config.Read("MasterNWN2ServerPort", &iPort, 0);
	if (iPort < 0 || iPort > 65535)
	{
		MasterLog("invalid MasterNWN2ServerPort, ignored", g_sIniFile);
		iPort = 0;
	}
	g_uIniPort = (u_short)iPort;

	ApplyMasterList();
}

//The port to announce : the ini first, then the one the game listens on
static u_short GetAnnouncedPort()
{
	if (g_uIniPort != 0)
		return g_uIniPort;

	return g_uGamePort;
}

static void ResolveMasters()
{
	for (auto& master : g_masters)
	{
		if (master.uNextResolve != 0 && (LONG)(GetTickCount() - master.uNextResolve) < 0)
			continue;

		//Blocking, but we are in our own thread
		hostent* he = gethostbyname(master.sName.c_str());
		bool bOk = he != NULL && he->h_addrtype == AF_INET && he->h_addr_list[0] != NULL;

		if (bOk)
			master.uIp = *(ULONG*)he->h_addr_list[0];
		else if (master.uNextResolve == 0 || master.bWasResolved)
			MasterLog("name not found", master.sName);

		master.bWasResolved = bOk;
		master.uNextResolve = GetTickCount() + (bOk ? RESOLVE_PERIOD : RESOLVE_RETRY);
		if (master.uNextResolve == 0)
			master.uNextResolve = 1;
	}
}

static void SendToMaster(const MasterServer& master, const char* cData, int iLen)
{
	SOCKET s = g_masterSocket;
	if (s == INVALID_SOCKET || master.uIp == 0)
		return;

	sockaddr_in sin = {};
	sin.sin_family = AF_INET;
	sin.sin_port = htons(master.uPort);
	sin.sin_addr.s_addr = master.uIp;

	if (g_bMasterReflector)
		ReflectorSendToDefaultGateway(s, cData, iLen, &sin);
	else
		sendto(s, cData, iLen, 0, (sockaddr*)&sin, sizeof(sin));
}

static void CheckIn(u_short uPort)
{
	char cPacket[6] = { 'B', 'M', 'S', 'T' };
	memcpy(cPacket + 4, &uPort, 2);

	for (size_t i = 0; i < g_masters.size(); i++)
	{
		MasterServer& master = g_masters[i];

		if (master.bSent)
		{
			bool bAnswering = master.bAnswered;
			master.bAnswered = false;
			if (bAnswering != master.bWasAnswering)
				MasterLog(bAnswering ? "answers" : "no answer", master.sName);
			master.bWasAnswering = bAnswering;
		}

		master.bSent = master.uIp != 0;
		master.bReported = false;

		//Don't send twice to the same address
		bool bDone = false;
		for (size_t j = 0; j < i; j++)
		{
			if (g_masters[j].uIp == master.uIp && g_masters[j].uPort == master.uPort)
				bDone = true;
		}

		if (!bDone)
			SendToMaster(master, cPacket, sizeof(cPacket));
	}
}

//A key and its value, each one with a length byte
static void AddPair(std::string& sPacket, const std::string& sKey, const std::string& sValue)
{
	std::string sCutKey = sKey.substr(0, 255);
	std::string sCut = sValue.substr(0, 255);

	sPacket += (char)sCutKey.size();
	sPacket += sCutKey;
	sPacket += (char)sCut.size();
	sPacket += sCut;
}

static void SendReports(u_short uPort)
{
	for (auto& master : g_masters)
	{
		if (!master.bTokenPending)
			continue;
		master.bTokenPending = false;

		//Only once by check-in
		if (!master.bSent || master.bReported)
			continue;
		master.bReported = true;

		std::string sPacket = "BMRP";
		sPacket.append(master.cToken, TOKEN_SIZE);
		sPacket.append((const char*)&uPort, 2);

		//"edition" is needed, otherwise we would be listed as an EE server
		AddPair(sPacket, "edition", "1.23");
		for (const auto& pair : g_metadata)
			AddPair(sPacket, pair.first, pair.second);

		SendToMaster(master, sPacket.data(), (int)sPacket.size());
	}
}

static void HandleMasterReply(const char* cData, int iLen, const sockaddr_in* pFrom)
{
	if (iLen < 4)
		return;

	bool bRequest = memcmp(cData, "BMRQ", 4) == 0;
	if (!bRequest && memcmp(cData, "BMSR", 4) != 0)
		return;

	for (auto& master : g_masters)
	{
		if (master.uIp != pFrom->sin_addr.s_addr || htons(master.uPort) != pFrom->sin_port)
			continue;

		master.bAnswered = true;

		//No report to send without metadata
		if (!bRequest || iLen < REPLY_DATA_SIZE || g_metadata.empty())
			continue;

		memcpy(master.cToken, cData + 4, TOKEN_SIZE);
		master.bTokenPending = true;
	}
}

bool QueueMasterReply(const char* cData, int iLen, const sockaddr_in* pFrom)
{
	if (iLen < 4 || (memcmp(cData, "BMRQ", 4) != 0 && memcmp(cData, "BMSR", 4) != 0))
		return false;

	LONG iWrite = g_iReplyWrite;
	LONG iNext = (iWrite + 1) % REPLY_QUEUE_SIZE;

	//Queue full, drop it
	if (iNext == g_iReplyRead)
		return true;

	MasterReply& reply = g_replies[iWrite];
	reply.from = *pFrom;
	reply.iLen = iLen < REPLY_DATA_SIZE ? iLen : REPLY_DATA_SIZE;
	memcpy(reply.cData, cData, reply.iLen);

	InterlockedExchange(&g_iReplyWrite, iNext);

	return true;
}

static void ReadQueuedReplies()
{
	while (g_iReplyRead != g_iReplyWrite)
	{
		const MasterReply& reply = g_replies[g_iReplyRead];
		HandleMasterReply(reply.cData, reply.iLen, &reply.from);

		InterlockedExchange(&g_iReplyRead, (g_iReplyRead + 1) % REPLY_QUEUE_SIZE);
	}
}

//Wait one second, and read the answers if we have our own socket
static void WaitAndListen()
{
	if (g_bMasterReflector)
	{
		WaitForSingleObject(g_hMasterStop, 1000);
		ReadQueuedReplies();
		return;
	}

	fd_set readSet;
	FD_ZERO(&readSet);
	FD_SET(g_masterSocket, &readSet);
	timeval wait = { 1, 0 };

	if (select(0, &readSet, NULL, NULL, &wait) != 1)
		return;

	char cData[64];
	sockaddr_in from = {};
	int iFromLen = sizeof(from);
	int iLen = recvfrom(g_masterSocket, cData, sizeof(cData), 0, (sockaddr*)&from, &iFromLen);

	//If error, wait a little to be sure to not become a busy loop
	if (iLen <= 0)
		WaitForSingleObject(g_hMasterStop, 100);
	else
		HandleMasterReply(cData, iLen, &from);
}

static DWORD WINAPI MasterThread(LPVOID)
{
	ULONG uNextCheckIn = GetTickCount();
	ULONG uNextIniCheck = GetTickCount();
	bool bGameLogged = false;

	while (WaitForSingleObject(g_hMasterStop, 0) != WAIT_OBJECT_0)
	{
		if ((LONG)(GetTickCount() - uNextIniCheck) >= 0)
		{
			ReadSettings();
			uNextIniCheck = GetTickCount() + INI_CHECK_PERIOD;
		}

		DownloadMasterList();

		ResolveMasters();

		//Nothing to announce until the game knows its port
		bool bGameReady = g_iGameReady != 0;
		u_short uPort = GetAnnouncedPort();

		if (bGameReady && !bGameLogged)
		{
			bGameLogged = true;
			if (!g_bGamePublic)
				MasterLog("server not public (GameSpy Enabled or -publicserver), no check-in", std::to_string(uPort));
			else if (uPort == 0)
				MasterLog("the game has no port, no check-in (see MasterNWN2ServerPort)", std::to_string(uPort));
			else
				MasterLog("announcing the port", std::to_string(uPort));
		}

		bool bAnnounce = bGameReady && g_bGamePublic && uPort != 0;

		//In reflector mode, wait to have the game socket
		if (bAnnounce && g_masterSocket != INVALID_SOCKET && (LONG)(GetTickCount() - uNextCheckIn) >= 0)
		{
			CheckIn(uPort);
			uNextCheckIn = GetTickCount() + CHECKIN_PERIOD;
		}

		SendReports(uPort);
		WaitAndListen();
	}

	return 0;
}

void SetMasterGameSocket(SOCKET s)
{
	if (g_bMasterReflector)
		g_masterSocket = s;
}

void SetMasterGameInfo(u_short uPort, bool bPublic)
{
	g_uGamePort = uPort;
	g_bGamePublic = bPublic;
	InterlockedExchange(&g_iGameReady, 1);
}

void StartMasterCheckIn(const char* cNWNXHome, const std::string& sIniFile, bool bUseReflector)
{
	g_sIniFile = sIniFile;
	g_sCacheFile = std::string(cNWNXHome) + "\\xp_bugfix_masters.cache";
	g_bMasterReflector = bUseReflector;

	if (!bUseReflector)
	{
		WSADATA wsaData;
		if (WSAStartup(MAKEWORD(2, 2), &wsaData) != 0)
			return;

		g_masterSocket = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
		if (g_masterSocket == INVALID_SOCKET)
			return;

		//Bind it now, we will listen on it even if nothing was sent yet
		sockaddr_in local = {};
		local.sin_family = AF_INET;
		if (bind(g_masterSocket, (sockaddr*)&local, sizeof(local)) != 0)
			return;
	}

	std::string sLogFile = std::string(cNWNXHome) + "\\xp_bugfix_masters.txt";
	g_MasterLogFile = _fsopen(sLogFile.c_str(), "w", _SH_DENYWR);

	g_hMasterStop = CreateEvent(NULL, TRUE, FALSE, NULL);
	if (g_hMasterStop == NULL)
		return;

	HANDLE hThread = CreateThread(NULL, 0, MasterThread, NULL, 0, NULL);
	if (hThread != NULL)
		CloseHandle(hThread);
}

void StopMasterCheckIn()
{
	//Called from DllMain : only signal, never wait for the thread here
	if (g_hMasterStop != NULL)
		SetEvent(g_hMasterStop);
}
