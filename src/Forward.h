// Tunnel forwarding: loopback sockets on one side, packets
// of the peer link on the other. No EOS here, so the selftest joins a join side and a host side by a stand-in link.
// One thread: Pump reads the sockets, Receive takes the link's packets.
//
// Game UDP: channel UdpChannel + (port - first port), unreliable. One byte before the datagram counts the game
// client's source address, so a new one (a travel to another server and back) gets a new socket on the host too.
// Service TCP: TcpChannel, reliable and ordered: [kind][stream id, 4 bytes][data]. An open's data is one byte: the
// Service or the Viewer, whose port may differ between the two sides.
#pragma once

#include "Protocol.h"

#include <winsock2.h>
#include <ws2tcpip.h>
#include <mswsock.h> // SIO_UDP_CONNRESET

#include <algorithm>
#include <cstdio>
#include <deque>
#include <functional>
#include <memory>

namespace tunnel
{
    constexpr uint8_t TcpChannel = 2;
    constexpr uint8_t UdpChannel = 10;
    constexpr size_t MaxGamePorts = 200;
    constexpr size_t MaxDatagram = MaxPacket - 1;
    constexpr size_t MaxChunk = MaxPacket - 5;
    constexpr size_t MaxStreams = 64; // per peer
    constexpr double FlowIdleSeconds = 120.0;

    enum class Stream : uint8_t { Open = 1, Data = 2, Close = 3 };
    enum class Target : uint8_t { Service = 0, Viewer = 1 };

    struct Ports
    {
        uint16_t Service = 7900;
        uint16_t First = 7777;
        uint16_t Last = 7808;
        uint16_t Viewer = 0; // 0: none. Join: where the browser connects; host: the Viewer's tunnel listener

        size_t Count() const { return static_cast<size_t>(Last - First) + 1; }
    };

    inline bool ParsePort(const std::string& Text, uint16_t& Value)
    {
        if(Text.empty() || Text.size() > 5 || Text.find_first_not_of("0123456789") != std::string::npos)
            return false;
        const long Parsed = std::stol(Text);
        if(Parsed < 1 || Parsed > 65535)
            return false;
        Value = static_cast<uint16_t>(Parsed);
        return true;
    }

    // "7900" and "7777-7808"; false when either is no port or range the tunnel can carry
    inline bool ParsePorts(const std::string& Service, const std::string& Game, Ports& Out)
    {
        if(!Service.empty() && !ParsePort(Service, Out.Service))
            return false;
        if(!Game.empty())
        {
            const size_t Dash = Game.find('-');
            if(Dash == std::string::npos || !ParsePort(Trim(Game.substr(0, Dash)), Out.First) || !ParsePort(Trim(Game.substr(Dash + 1)), Out.Last))
                return false;
        }
        return Out.Last >= Out.First && Out.Count() <= MaxGamePorts;
    }

    // ---- sockets, all non-blocking and on 127.0.0.1

    inline bool StartSockets()
    {
        WSADATA Data;
        return WSAStartup(MAKEWORD(2, 2), &Data) == 0;
    }

    inline sockaddr_in Loopback(uint16_t Port)
    {
        sockaddr_in Address = {};
        Address.sin_family = AF_INET;
        Address.sin_port = htons(Port);
        Address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        return Address;
    }

    struct Socket
    {
        SOCKET Handle = INVALID_SOCKET;

        Socket() = default;
        explicit Socket(SOCKET InHandle) : Handle(InHandle) {}
        Socket(Socket&& Other) noexcept : Handle(Other.Handle) { Other.Handle = INVALID_SOCKET; }
        Socket& operator=(Socket&& Other) noexcept
        {
            if(this != &Other)
            {
                Close();
                Handle = Other.Handle;
                Other.Handle = INVALID_SOCKET;
            }
            return *this;
        }
        ~Socket() { Close(); }
        Socket(const Socket&) = delete;
        Socket& operator=(const Socket&) = delete;

        bool IsOpen() const { return Handle != INVALID_SOCKET; }
        void Close()
        {
            if(IsOpen())
                closesocket(Handle);
            Handle = INVALID_SOCKET;
        }
    };

    inline bool NonBlocking(SOCKET Handle)
    {
        u_long On = 1;
        return ioctlsocket(Handle, FIONBIO, &On) == 0;
    }

    inline Socket UdpSocket()
    {
        Socket Out(socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP));
        if(!Out.IsOpen() || !NonBlocking(Out.Handle))
            return {};
        // Without this, a datagram to a closed port makes a later receive fail
        BOOL bReport = FALSE;
        DWORD Returned = 0;
        WSAIoctl(Out.Handle, SIO_UDP_CONNRESET, &bReport, sizeof(bReport), nullptr, 0, &Returned, nullptr, nullptr);
        const int Buffer = 1024 * 1024;
        setsockopt(Out.Handle, SOL_SOCKET, SO_RCVBUF, reinterpret_cast<const char*>(&Buffer), sizeof(Buffer));
        setsockopt(Out.Handle, SOL_SOCKET, SO_SNDBUF, reinterpret_cast<const char*>(&Buffer), sizeof(Buffer));
        return Out;
    }

    // Bound for this program alone, so a port another program holds is an error and not shared
    inline Socket Bound(int Type, uint16_t Port)
    {
        Socket Out = Type == SOCK_DGRAM ? UdpSocket() : Socket(socket(AF_INET, SOCK_STREAM, IPPROTO_TCP));
        if(!Out.IsOpen() || !NonBlocking(Out.Handle))
            return {};
        const BOOL bExclusive = TRUE;
        setsockopt(Out.Handle, SOL_SOCKET, SO_EXCLUSIVEADDRUSE, reinterpret_cast<const char*>(&bExclusive), sizeof(bExclusive));
        const sockaddr_in Address = Loopback(Port);
        if(bind(Out.Handle, reinterpret_cast<const sockaddr*>(&Address), sizeof(Address)) != 0)
            return {};
        if(Type == SOCK_STREAM && listen(Out.Handle, 32) != 0)
            return {};
        return Out;
    }

    inline Socket Connected(int Type, uint16_t Port)
    {
        Socket Out = Type == SOCK_DGRAM ? UdpSocket() : Socket(socket(AF_INET, SOCK_STREAM, IPPROTO_TCP));
        if(!Out.IsOpen() || !NonBlocking(Out.Handle))
            return {};
        const sockaddr_in Address = Loopback(Port);
        if(connect(Out.Handle, reinterpret_cast<const sockaddr*>(&Address), sizeof(Address)) != 0 && WSAGetLastError() != WSAEWOULDBLOCK)
            return {};
        return Out;
    }

    // ---- one side of the tunnel towards one peer

    struct Counts
    {
        uint64_t UdpOut = 0;   // datagrams sent into the link
        uint64_t UdpIn = 0;    // datagrams taken out of it
        uint64_t TooBig = 0;   // datagrams over the link's packet size, dropped
        uint64_t Streams = 0;  // TCP connections carried
        uint64_t Overfull = 0; // TCP connections closed because their reader fell too far behind
    };

    // Bytes that came over the link for a TCP reader that has not taken them yet (review 2026-11-29: 8 MiB per stream
    // and 64 streams per peer had no ceiling above them). A Data message that would go over any of the three closes
    // its stream: the reader was too slow, and a web or Service client reconnects. Backpressure through the link is
    // not possible, since the link is shared with the game's UDP.
    struct WaitLimits
    {
        size_t Stream = 8 * 1024 * 1024;   // one connection
        size_t Peer = 16 * 1024 * 1024;    // all of one peer's connections
        size_t Process = 64 * 1024 * 1024; // every peer of this tunnel
    };

    // Waiting bytes of all forwarders of this process (one thread)
    inline size_t& ProcessWaiting()
    {
        static size_t Total = 0;
        return Total;
    }

    class Forwarder
    {
    public:
        // False: the link took nothing; a reliable packet is offered again later
        using SendFn = std::function<bool(uint8_t Channel, const Bytes& Data, bool bReliable)>;

        Counts Count;
        uint16_t ViewerAt = 0; // join: the port the Viewer is listened for on; 0: none was free

        Forwarder(bool bInHost, const Ports& InPorts, SendFn InSend, WaitLimits InLimits = WaitLimits())
            : bHost(bInHost), Port(InPorts), Send(std::move(InSend)), Limits(InLimits), Flows(InPorts.Count())
        {
        }

        ~Forwarder()
        {
            ProcessWaiting() -= PeerWaiting;
        }

        Forwarder(const Forwarder&) = delete;
        Forwarder& operator=(const Forwarder&) = delete;

        // The join side's ports on this PC. False with the port that something else holds.
        bool Listen(uint16_t& Failed)
        {
            Listener = Bound(SOCK_STREAM, Port.Service);
            if(!Listener.IsOpen())
            {
                Failed = Port.Service;
                return false;
            }
            for(size_t Index = 0; Index < Flows.size(); ++Index)
            {
                Flows[Index].Link = Bound(SOCK_DGRAM, static_cast<uint16_t>(Port.First + Index));
                if(!Flows[Index].Link.IsOpen())
                {
                    Failed = static_cast<uint16_t>(Port.First + Index);
                    return false;
                }
            }
            // The Viewer is an extra: another port will do, and without one the game still works
            if(Port.Viewer != 0)
            {
                for(const uint16_t Wanted : { Port.Viewer, uint16_t(4310), uint16_t(8080) })
                {
                    ViewerListener = Bound(SOCK_STREAM, Wanted);
                    if(ViewerListener.IsOpen())
                    {
                        ViewerAt = Wanted;
                        break;
                    }
                }
            }
            return true;
        }

        // Whether the link may be used; until then TCP data waits in its sockets and datagrams are dropped
        void SetOpen(bool bInOpen)
        {
            if(bOpen && !bInOpen)
                Reset();
            bOpen = bInOpen;
        }

        // The link is gone: its streams end, and the host's sockets with them
        void Reset()
        {
            Streams.clear();
            ProcessWaiting() -= PeerWaiting;
            PeerWaiting = 0;
            Waiting.clear();
            if(bHost)
                for(Flow& Each : Flows)
                    Each.Link.Close();
        }

        void Pump(double Now)
        {
            Flush();
            PumpUdp(Now);
            if(!bHost)
            {
                Accept(Listener, Target::Service);
                Accept(ViewerListener, Target::Viewer);
            }
            PumpTcp();
        }

        void Receive(uint8_t Channel, const uint8_t* Data, size_t Size, double Now)
        {
            if(Channel == TcpChannel)
                ReceiveTcp(Data, Size);
            else if(Channel >= UdpChannel && static_cast<size_t>(Channel - UdpChannel) < Flows.size() && Size >= 1)
                ReceiveUdp(Channel - UdpChannel, Data, Size, Now);
        }

        size_t OpenStreams() const { return Streams.size(); }
        size_t WaitingBytes() const { return PeerWaiting; }

    private:
        struct Flow
        {
            Socket Link;           // join: bound to the game port; host: connected to it
            sockaddr_in Game = {}; // join: where the game client sends from
            bool bGame = false;
            uint8_t Generation = 0;
            double LastUse = 0.0;
        };

        struct TcpStream
        {
            Socket Link;
            Bytes Pending;       // to write to the socket, from Written on (a cursor: no shifting after each write)
            size_t Written = 0;
            bool bEnded = false; // the other side closed: close once written

            size_t Left() const { return Pending.size() - Written; }
        };

        bool bHost;
        bool bOpen = false;
        Ports Port;
        SendFn Send;
        WaitLimits Limits;
        size_t PeerWaiting = 0; // the Left() of every stream
        Socket Listener;
        Socket ViewerListener;
        std::vector<Flow> Flows;
        std::map<uint32_t, TcpStream> Streams;
        std::deque<Bytes> Waiting; // TCP messages the link has not taken, in order
        uint32_t NextStream = 0;

        void PumpUdp(double Now)
        {
            uint8_t Buffer[2048];
            for(size_t Index = 0; Index < Flows.size(); ++Index)
            {
                Flow& Each = Flows[Index];
                if(!Each.Link.IsOpen())
                    continue;
                for(int Turn = 0; Turn < 128; ++Turn)
                {
                    sockaddr_in From = {};
                    int FromSize = sizeof(From);
                    const int Size = recvfrom(Each.Link.Handle, reinterpret_cast<char*>(Buffer + 1), sizeof(Buffer) - 1, 0,
                                              reinterpret_cast<sockaddr*>(&From), &FromSize);
                    if(Size < 0)
                    {
                        // A datagram longer than the buffer
                        if(WSAGetLastError() != WSAEMSGSIZE)
                            break;
                        ++Count.TooBig;
                        continue;
                    }
                    if(!bHost && (!Each.bGame || From.sin_port != Each.Game.sin_port))
                    {
                        Each.Game = From;
                        Each.bGame = true;
                        ++Each.Generation;
                    }
                    Each.LastUse = Now;
                    if(!bOpen)
                        continue;
                    if(static_cast<size_t>(Size) > MaxDatagram)
                    {
                        if(Count.TooBig++ == 0)
                            std::printf("[Tunnel] a datagram of %d bytes is too long for the link: dropped\n", Size);
                        continue;
                    }
                    Buffer[0] = Each.Generation;
                    if(Send(static_cast<uint8_t>(UdpChannel + Index), Bytes(Buffer, Buffer + 1 + Size), false))
                        ++Count.UdpOut;
                }
                if(bHost && Now - Each.LastUse > FlowIdleSeconds)
                    Each.Link.Close();
            }
        }

        void ReceiveUdp(size_t Index, const uint8_t* Data, size_t Size, double Now)
        {
            if(!bOpen)
                return;
            Flow& Each = Flows[Index];
            const char* Datagram = reinterpret_cast<const char*>(Data + 1);
            const int Length = static_cast<int>(Size - 1);
            if(bHost)
            {
                if(!Each.Link.IsOpen() || Each.Generation != Data[0])
                {
                    Each.Link = Connected(SOCK_DGRAM, static_cast<uint16_t>(Port.First + Index));
                    Each.Generation = Data[0];
                    if(!Each.Link.IsOpen())
                        return;
                }
                Each.LastUse = Now;
                send(Each.Link.Handle, Datagram, Length, 0);
            }
            else
            {
                // An answer to an earlier source address would only confuse the new connection
                if(!Each.bGame || Each.Generation != Data[0])
                    return;
                sendto(Each.Link.Handle, Datagram, Length, 0, reinterpret_cast<const sockaddr*>(&Each.Game), sizeof(Each.Game));
            }
            ++Count.UdpIn;
        }

        static bool Failed(const Socket& Link)
        {
            fd_set Errors;
            FD_ZERO(&Errors);
            FD_SET(Link.Handle, &Errors);
            const timeval None = {};
            return select(0, nullptr, nullptr, &Errors, &None) > 0;
        }

        static Bytes Frame(Stream Kind, uint32_t Id, const uint8_t* Data = nullptr, size_t Size = 0)
        {
            Bytes Out(5 + Size);
            Out[0] = static_cast<uint8_t>(Kind);
            std::memcpy(Out.data() + 1, &Id, 4);
            if(Size > 0)
                std::memcpy(Out.data() + 5, Data, Size);
            return Out;
        }

        void Queue(Bytes Message)
        {
            Waiting.push_back(std::move(Message));
            Flush();
        }

        void Flush()
        {
            // Held back until the link is open: the host would drop them
            while(bOpen && !Waiting.empty() && Send(TcpChannel, Waiting.front(), true))
                Waiting.pop_front();
        }

        void Accept(const Socket& From, Target To)
        {
            if(!From.IsOpen())
                return;
            while(Streams.size() < MaxStreams)
            {
                Socket Next(accept(From.Handle, nullptr, nullptr));
                if(!Next.IsOpen())
                    return;
                NonBlocking(Next.Handle);
                const uint32_t Id = ++NextStream;
                Streams[Id].Link = std::move(Next);
                ++Count.Streams;
                // Before the link is open the host hears of it from the first read
                const uint8_t Which = static_cast<uint8_t>(To);
                Queue(Frame(Stream::Open, Id, &Which, 1));
            }
        }

        // Drops a stream and its waiting bytes from the budgets
        void Forget(std::map<uint32_t, TcpStream>::iterator Found)
        {
            const size_t Left = Found->second.Left();
            PeerWaiting -= Left;
            ProcessWaiting() -= Left;
            Streams.erase(Found);
        }

        void PumpTcp()
        {
            uint8_t Buffer[MaxChunk];
            std::vector<uint32_t> Done;
            for(auto& [Id, Each] : Streams)
            {
                // Write what came from the link
                while(Each.Left() > 0)
                {
                    const int Sent = send(Each.Link.Handle, reinterpret_cast<const char*>(Each.Pending.data() + Each.Written),
                                          static_cast<int>(std::min<size_t>(Each.Left(), 65536)), 0);
                    if(Sent <= 0)
                        break; // not connected yet or full; a broken socket shows at the read
                    Each.Written += static_cast<size_t>(Sent);
                    PeerWaiting -= static_cast<size_t>(Sent);
                    ProcessWaiting() -= static_cast<size_t>(Sent);
                }
                // The written front goes once it is the larger part, so moves stay proportional to what is written
                if(Each.Written > 0 && Each.Written * 2 >= Each.Pending.size())
                {
                    Each.Pending.erase(Each.Pending.begin(), Each.Pending.begin() + static_cast<std::ptrdiff_t>(Each.Written));
                    Each.Written = 0;
                }
                if(Each.bEnded && Each.Left() == 0)
                {
                    Done.push_back(Id);
                    continue;
                }
                // Read only while the link keeps up
                for(int Turn = 0; Turn < 32 && bOpen && Waiting.empty() && !Each.bEnded; ++Turn)
                {
                    const int Size = recv(Each.Link.Handle, reinterpret_cast<char*>(Buffer), sizeof(Buffer), 0);
                    if(Size > 0)
                    {
                        Queue(Frame(Stream::Data, Id, Buffer, static_cast<size_t>(Size)));
                        continue;
                    }
                    const int Error = Size < 0 ? WSAGetLastError() : 0;
                    // WSAENOTCONN: the connect is still under way
                    if(Size < 0 && (Error == WSAEWOULDBLOCK || Error == WSAENOTCONN))
                        break;
                    Queue(Frame(Stream::Close, Id));
                    Done.push_back(Id);
                    break;
                }
                // A connect that failed does not show at the read on Windows
                if((Done.empty() || Done.back() != Id) && Failed(Each.Link))
                {
                    Queue(Frame(Stream::Close, Id));
                    Done.push_back(Id);
                }
            }
            for(uint32_t Id : Done)
                Forget(Streams.find(Id));
        }

        void ReceiveTcp(const uint8_t* Data, size_t Size)
        {
            if(!bOpen || Size < 5)
                return;
            const Stream Kind = static_cast<Stream>(Data[0]);
            uint32_t Id = 0;
            std::memcpy(&Id, Data + 1, 4);
            if(Kind == Stream::Open)
            {
                if(!bHost)
                    return;
                if(const auto Old = Streams.find(Id); Old != Streams.end())
                    Forget(Old);
                // Only these two ports can be asked for
                const uint16_t To = Size != 6 ? 0 : Data[5] == static_cast<uint8_t>(Target::Service) ? Port.Service
                    : Data[5] == static_cast<uint8_t>(Target::Viewer) ? Port.Viewer : 0;
                Socket Link = To != 0 && Streams.size() < MaxStreams ? Connected(SOCK_STREAM, To) : Socket();
                if(!Link.IsOpen())
                {
                    Queue(Frame(Stream::Close, Id));
                    return;
                }
                Streams[Id].Link = std::move(Link);
                ++Count.Streams;
                return;
            }
            const auto Found = Streams.find(Id);
            if(Found == Streams.end())
                return;
            if(Kind == Stream::Close)
                Found->second.bEnded = true;
            else if(Kind == Stream::Data)
            {
                const size_t More = Size - 5;
                if(Found->second.Left() + More > Limits.Stream || PeerWaiting + More > Limits.Peer || ProcessWaiting() + More > Limits.Process)
                {
                    if(Count.Overfull++ == 0)
                        std::printf("[Tunnel] a service connection fell %zu bytes behind (all: %zu here, %zu in the tunnel): closed\n",
                                    Found->second.Left(), PeerWaiting, ProcessWaiting());
                    Queue(Frame(Stream::Close, Id));
                    Forget(Found);
                    return;
                }
                Found->second.Pending.insert(Found->second.Pending.end(), Data + 5, Data + Size);
                PeerWaiting += More;
                ProcessWaiting() += More;
            }
        }
    };
}
