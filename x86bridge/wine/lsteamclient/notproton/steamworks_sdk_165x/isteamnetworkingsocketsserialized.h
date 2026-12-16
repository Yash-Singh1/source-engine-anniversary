/* Copied from NotProton (https://github.com/NotProtonNot/NotProton), commit 927eb54dc0759cb3f32fa9c213455010c13a7742:
 * https://github.com/NotProtonNot/NotProton/blob/927eb54dc0759cb3f32fa9c213455010c13a7742/lsteamclient/steamworks_sdk_165x/isteamnetworkingsocketsserialized.h
 * Licensed as Proton's lsteamclient, see LICENSE in this directory. */
#ifndef ISTEAMNETWORKINGSOCKETSSERIALIZED_H
#define ISTEAMNETWORKINGSOCKETSSERIALIZED_H

#include <stdio.h>
#include "steamtypes.h"
#include "steamclientpublic.h"
#include "steamnetworkingtypes.h"

class ISteamNetworkingSocketsSerialized
{
public:
	virtual void SendP2PRendezvous( CSteamID steamIDRemote, uint32 unConnectionIDSrc, const void *pMsgRendezvous, uint32 cbRendezvous ) = 0;
	virtual void SendP2PConnectionFailure( CSteamID steamIDRemote, uint32 unConnectionIDDest, uint32 nReason, const char *pszReason ) = 0;
	virtual SteamAPICall_t GetCertAsync() = 0;
	virtual int GetNetworkConfigJSON( void *buf, uint32 cbBuf, const char *pszLauncherPartner ) = 0;
	virtual void CacheRelayTicket( const void *pTicket, uint32 cbTicket ) = 0;
	virtual uint32 GetCachedRelayTicketCount() = 0;
	virtual int GetCachedRelayTicket( uint32 idxTicket, void *buf, uint32 cbBuf ) = 0;
	virtual void PostConnectionStateMsg( const void *pMsg, uint32 cbMsg ) = 0;
	virtual bool GetSTUNServer( int idxServer, char *buf, uint32 cbBuf ) = 0;
	virtual uint32 AllowDirectConnectToPeer( const SteamNetworkingIdentity &identityRemote ) = 0;
	virtual SteamAPICall_t BeginAsyncRequestFakeIP( int nNumPorts ) = 0;
};

#define STEAMNETWORKINGSOCKETSSERIALIZED_INTERFACE_VERSION "SteamNetworkingSocketsSerialized005"

#endif
