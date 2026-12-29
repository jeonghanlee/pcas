/*************************************************************************\
* EPICS BASE is distributed subject to a Software License Agreement found
* in file LICENSE that is included with this distribution.
\*************************************************************************/

/*
 * Check the host that the server passes to casPV::createChannel().
 *
 * A client using a raw socket claims a host name that is not its address.
 * Without asCheckClientIP the server passes that name on. With it, the
 * server passes the address of the connection instead. A search over TCP at
 * a debug level above 6 must not change the host in either case.
 *
 * The cases that set asCheckClientIP are skipped when the library does not
 * define CAS_HAS_CHECK_CLIENT_IP.
 */

#include <stdio.h>
#include <string.h>

#include <string>
#include <vector>

#include "asLib.h"
#include "caProto.h"
#include "envDefs.h"
#include "epicsTime.h"
#include "epicsTypes.h"
#include "epicsUnitTest.h"
#include "fdManager.h"
#include "osiSock.h"
#include "testMain.h"

#include "casdef.h"

namespace {

const double timeout = 10.; // seconds
const epicsUInt16 minorVersion = 13u;
const unsigned quietLevel = 0u;
const unsigned searchPrintLevel = 7u; // searchAction() prints above 6

// nil terminated and padded to a multiple of 8 bytes
const char pvName[8] = "test";
const char claimedHost[16] = "10.9.9.9";
const char userName[8] = "tester";
const char peerAddress[] = "127.0.0.1";

std::string hostSeen; // host of the last createChannel() call

class TestPV : public casPV {
public:
    const char * getName () const { return pvName; }
    aitEnum bestExternalType () const { return aitEnumFloat64; }
    void destroy () {} // owned by the test
    casChannel * createChannel ( const casCtx & ctx,
        const char * const, const char * const pHostName )
    {
        hostSeen = pHostName;
        return new casChannel ( ctx );
    }
};

class TestServer : public caServer {
public:
    explicit TestServer ( TestPV & pvIn ) : pv ( pvIn ) {}
    pvExistReturn pvExistTest ( const casCtx &, const caNetAddr &, const char * )
    {
        return pverExistsHere;
    }
    pvAttachReturn pvAttach ( const casCtx &, const char * )
    {
        return this->pv;
    }
private:
    TestPV & pv;
};

class Client {
public:
    explicit Client ( unsigned short port ) : nCreated ( 0u )
    {
        this->sock = epicsSocketCreate ( AF_INET, SOCK_STREAM, IPPROTO_TCP );
        if ( this->sock == INVALID_SOCKET ) {
            testAbort ( "can't create client socket" );
        }
        osiSockAddr addr;
        memset ( & addr, 0, sizeof ( addr ) );
        addr.ia.sin_family = AF_INET;
        addr.ia.sin_addr.s_addr = htonl ( INADDR_LOOPBACK );
        addr.ia.sin_port = htons ( port );
        if ( connect ( this->sock, & addr.sa, sizeof ( addr.ia ) ) ) {
            testAbort ( "can't connect to test server" );
        }
        osiSockIoctl_t yes = 1;
        if ( socket_ioctl ( this->sock, FIONBIO, & yes ) ) {
            testAbort ( "can't set client socket non-blocking" );
        }
    }
    ~Client () { epicsSocketDestroy ( this->sock ); }

    // add a message to the output buffer
    void add ( unsigned cmd, unsigned type, unsigned count,
        epicsUInt32 cid, epicsUInt32 available,
        const void * pPayload = 0, unsigned size = 0u )
    {
        caHdr hdr;
        hdr.m_cmmd = htons ( static_cast < epicsUInt16 > ( cmd ) );
        hdr.m_postsize = htons ( static_cast < epicsUInt16 > ( size ) );
        hdr.m_dataType = htons ( static_cast < epicsUInt16 > ( type ) );
        hdr.m_count = htons ( static_cast < epicsUInt16 > ( count ) );
        hdr.m_cid = htonl ( cid );
        hdr.m_available = htonl ( available );
        const char * p = reinterpret_cast < const char * > ( & hdr );
        this->out.insert ( this->out.end (), p, p + sizeof ( hdr ) );
        if ( size ) {
            p = static_cast < const char * > ( pPayload );
            this->out.insert ( this->out.end (), p, p + size );
        }
    }

    // claim a host name, optionally search, then create a channel
    void createChannel ( bool search )
    {
        this->add ( CA_PROTO_VERSION, 0u, minorVersion, 0u, 0u );
        this->add ( CA_PROTO_HOST_NAME, 0u, 0u, 0u, 0u,
            claimedHost, sizeof ( claimedHost ) );
        this->add ( CA_PROTO_CLIENT_NAME, 0u, 0u, 0u, 0u,
            userName, sizeof ( userName ) );
        if ( search ) {
            this->add ( CA_PROTO_SEARCH, DOREPLY, minorVersion, 1u, 1u,
                pvName, sizeof ( pvName ) );
        }
        this->add ( CA_PROTO_CREATE_CHAN, 0u, 0u, 1u, minorVersion,
            pvName, sizeof ( pvName ) );
        int size = static_cast < int > ( this->out.size () );
        if ( send ( this->sock, & this->out[0], size, 0 ) != size ) {
            testAbort ( "client can't send" );
        }
        this->out.clear ();

        const epicsTime start = epicsTime::getCurrent ();
        while ( ! this->nCreated && epicsTime::getCurrent () - start < timeout ) {
            fileDescriptorManager.process ( 0.002 );
            this->receive ();
        }
        if ( ! this->nCreated ) {
            testAbort ( "channel was not created" );
        }
    }

private:
    SOCKET sock;
    unsigned nCreated;
    std::vector < char > out;
    std::vector < char > in;

    void receive ()
    {
        char buf[4096];
        int n;
        while ( ( n = recv ( this->sock, buf, sizeof ( buf ), 0 ) ) > 0 ) {
            this->in.insert ( this->in.end (), buf, buf + n );
        }
        size_t pos = 0u;
        caHdr hdr;
        while ( this->in.size () - pos >= sizeof ( hdr ) ) {
            memcpy ( & hdr, & this->in[pos], sizeof ( hdr ) );
            size_t size = sizeof ( hdr ) + ntohs ( hdr.m_postsize );
            if ( this->in.size () - pos < size ) {
                break;
            }
            pos += size;
            if ( ntohs ( hdr.m_cmmd ) == CA_PROTO_CREATE_CHAN ) {
                this->nCreated++;
            }
        }
        this->in.erase ( this->in.begin (), this->in.begin () + pos );
    }

    Client ( const Client & );
    Client & operator = ( const Client & );
};

// the host that createChannel() gets for a new client
std::string hostFor ( TestServer & server, unsigned short port,
    unsigned debugLevel, bool search )
{
    server.setDebugLevel ( debugLevel );
    hostSeen = "(createChannel was not called)";
    Client client ( port );
    client.createChannel ( search );
    server.setDebugLevel ( quietLevel );
    return hostSeen;
}

void testHost ( TestServer & server, unsigned short port,
    const char * pExpected, const char * pCase )
{
    std::string host = hostFor ( server, port, quietLevel, false );
    testOk ( host == pExpected, "%s: host is \"%s\" (expected \"%s\")",
        pCase, host.c_str (), pExpected );
    host = hostFor ( server, port, searchPrintLevel, true );
    testOk ( host == pExpected,
        "%s, search at debug level %u: host is \"%s\" (expected \"%s\")",
        pCase, searchPrintLevel, host.c_str (), pExpected );
}

// find a port that is currently unused
unsigned short findPort ()
{
    SOCKET s = epicsSocketCreate ( AF_INET, SOCK_STREAM, IPPROTO_TCP );
    osiSockAddr addr;
    memset ( & addr, 0, sizeof ( addr ) );
    addr.ia.sin_family = AF_INET;
    addr.ia.sin_addr.s_addr = htonl ( INADDR_LOOPBACK );
    osiSocklen_t len = sizeof ( addr );
    if ( s == INVALID_SOCKET ||
            bind ( s, & addr.sa, sizeof ( addr.ia ) ) ||
            getsockname ( s, & addr.sa, & len ) ) {
        testAbort ( "can't find a free port" );
    }
    epicsSocketDestroy ( s );
    return ntohs ( addr.ia.sin_port );
}

} // namespace

MAIN ( casCheckClientIPTest )
{
    testPlan ( 4 );

    osiSockAttach ();
    unsigned short port = findPort ();
    char portStr[16];
    sprintf ( portStr, "%u", port );
    epicsEnvSet ( "EPICS_CAS_SERVER_PORT", portStr );
    epicsEnvSet ( "EPICS_CAS_INTF_ADDR_LIST", "127.0.0.1" );
    epicsEnvSet ( "EPICS_CAS_AUTO_BEACON_ADDR_LIST", "NO" );
    epicsEnvSet ( "EPICS_CAS_BEACON_ADDR_LIST", "127.0.0.1" );

    {
        TestPV pv;
        TestServer server ( pv );
        testHost ( server, port, claimedHost, "claimed name" );
#ifdef CAS_HAS_CHECK_CLIENT_IP
        asCheckClientIP = 1;
        testHost ( server, port, peerAddress, "asCheckClientIP" );
        asCheckClientIP = 0;
#else
        testSkip ( 2, "the library does not obey asCheckClientIP" );
#endif
    }

    osiSockRelease ();
    return testDone ();
}
