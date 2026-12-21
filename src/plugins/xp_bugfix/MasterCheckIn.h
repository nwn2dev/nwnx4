#pragma once

//winsock2.h has to be included before
#include <string>

//Check the server in with the master servers, from a background thread
void StartMasterCheckIn(const char* cNWNXHome, const std::string& sIniFile, bool bUseReflector);

void StopMasterCheckIn();

//Called by the game thread, once the game port is final. uPort is 0 if the game has no port
void SetMasterGameInfo(u_short uPort, bool bPublic);

//Reflector mode only : the game socket, the one the gateways talk to
void SetMasterGameSocket(SOCKET s);

//Reflector mode only : return true if the datagram is a master answer, kept for our thread
bool QueueMasterReply(const char* cData, int iLen, const sockaddr_in* pFrom);
