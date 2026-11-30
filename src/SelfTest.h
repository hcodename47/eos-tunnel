// `seeded-tunnel selftest`: the settings and message bytes, then the forwarding with a stand-in link between a join
// side and a host side on this PC. Everything stays on 127.0.0.1; EOS is not touched.
#pragma once

#include "Forward.h"

#include <chrono>
#include <thread>

namespace tunnel
{
    struct SelfTest
    {
        int Failed = 0;

        void Check(bool bOk, const char* What)
        {
            if(!bOk)
            {
                std::printf("FAIL %s\n", What);
                ++Failed;
            }
        }

        void Messages()
        {
            const Settings Parsed = ParseSettings("\xEF\xBB\xBF# a comment\r\n product_id = abc \r\njoin_key=a=b\r\nnothing\r\n");
            Check(Parsed.size() == 2 && Parsed.at("product_id") == "abc" && Parsed.at("join_key") == "a=b", "settings lines");

            const std::string Key = "correct horse";
            const Bytes Hello = EncodeHello(Key);
            Check(CheckHello(Hello.data(), Hello.size(), Key) == HelloCheck::Ok, "the right key");
            Check(CheckHello(Hello.data(), Hello.size(), "correct horsf") == HelloCheck::WrongKey, "another key");
            Check(CheckHello(Hello.data(), Hello.size(), Key + "!") == HelloCheck::WrongKey, "a longer key");
            Check(CheckHello(Hello.data(), Hello.size() - 1, Key) == HelloCheck::WrongKey, "a shorter key");
            Bytes Other = Hello;
            Other[4] = ProtocolVersion + 1;
            Check(CheckHello(Other.data(), Other.size(), Key) == HelloCheck::OtherVersion, "another version");
            Check(CheckHello(Other.data(), 3, Key) == HelloCheck::NotAHello, "too short");

            const Bytes Ping = EncodePing(7, 123456789ull, 1100);
            uint32_t Sequence = 0;
            uint64_t SentAt = 0;
            Check(Ping.size() == 1100 && DecodePing(Ping.data(), Ping.size(), Sequence, SentAt) && Sequence == 7 && SentAt == 123456789ull, "ping round trip");

            Ports Range;
            Check(ParsePorts("", "", Range) && Range.Service == 7900 && Range.First == 7777 && Range.Last == 7808, "default ports");
            Check(ParsePorts("8000", "100 - 110", Range) && Range.Service == 8000 && Range.Count() == 11, "ports");
            Check(!ParsePorts("0", "", Range) && !ParsePorts("", "10-5", Range) && !ParsePorts("", "7777", Range) && !ParsePorts("", "1000-2000", Range)
                      && !ParsePorts("70000", "", Range),
                  "bad ports");
        }

        // ---- forwarding

        struct Packet
        {
            uint8_t Channel;
            Bytes Data;
        };

        std::deque<Packet> ToHost, ToJoin;
        int Reliable = 0;
        std::unique_ptr<Forwarder> Join, Host;

        // Refuses every third reliable packet, as a full send queue does
        Forwarder::SendFn Into(std::deque<Packet>& Queue)
        {
            return [this, &Queue](uint8_t Channel, const Bytes& Data, bool bReliable) {
                if(Data.size() > MaxPacket || (bReliable && ++Reliable % 3 == 0))
                    return false;
                Queue.push_back({ Channel, Data });
                return true;
            };
        }

        double Time = 0.0;

        void Step()
        {
            Time += 0.001;
            Join->Pump(Time);
            Host->Pump(Time);
            for(; !ToHost.empty(); ToHost.pop_front())
                Host->Receive(ToHost.front().Channel, ToHost.front().Data.data(), ToHost.front().Data.size(), Time);
            for(; !ToJoin.empty(); ToJoin.pop_front())
                Join->Receive(ToJoin.front().Channel, ToJoin.front().Data.data(), ToJoin.front().Data.size(), Time);
        }

        // Steps until Done, for at most five seconds
        bool Until(const std::function<bool()>& Done)
        {
            const auto End = std::chrono::steady_clock::now() + std::chrono::seconds(5);
            while(std::chrono::steady_clock::now() < End)
            {
                Step();
                if(Done())
                    return true;
                std::this_thread::sleep_for(std::chrono::milliseconds(1));
            }
            return false;
        }

        // Reads what is there; true once the other end has closed
        static bool Drain(const Socket& From, Bytes& Into)
        {
            char Buffer[4096];
            for(;;)
            {
                const int Size = recv(From.Handle, Buffer, sizeof(Buffer), 0);
                if(Size > 0)
                    Into.insert(Into.end(), Buffer, Buffer + Size);
                else
                    return Size == 0 || (WSAGetLastError() != WSAEWOULDBLOCK && WSAGetLastError() != WSAENOTCONN);
            }
        }

        void Tcp(const Ports& Near, const Ports& Far)
        {
            Socket Service = Bound(SOCK_STREAM, Far.Service);
            Check(Service.IsOpen(), "the stand-in service listens");

            // Connect and send before the link is open: the data must wait, not be lost
            Socket Client = Connected(SOCK_STREAM, Near.Service);
            Bytes Sent(200000);
            for(size_t Index = 0; Index < Sent.size(); ++Index)
                Sent[Index] = static_cast<uint8_t>(Index * 31 + Index / 251);
            size_t Written = 0;
            Socket Served;
            Bytes AtService, Answered;
            size_t Echoed = 0;
            const auto Turn = [&]() {
                if(Written < Sent.size())
                {
                    const int Size = send(Client.Handle, reinterpret_cast<const char*>(Sent.data() + Written), static_cast<int>(Sent.size() - Written), 0);
                    Written += Size > 0 ? static_cast<size_t>(Size) : 0;
                }
                if(!Served.IsOpen())
                {
                    Served = Socket(accept(Service.Handle, nullptr, nullptr));
                    if(Served.IsOpen())
                        NonBlocking(Served.Handle);
                }
                else
                {
                    Drain(Served, AtService);
                    if(Echoed < AtService.size())
                    {
                        const int Size = send(Served.Handle, reinterpret_cast<const char*>(AtService.data() + Echoed), static_cast<int>(AtService.size() - Echoed), 0);
                        Echoed += Size > 0 ? static_cast<size_t>(Size) : 0;
                    }
                }
                Drain(Client, Answered);
            };
            for(int Index = 0; Index < 50; ++Index)
            {
                Turn();
                Step();
            }
            Check(!Served.IsOpen() && ToHost.empty(), "nothing crosses a closed link");
            Join->SetOpen(true);
            Host->SetOpen(true);
            Check(Until([&]() { Turn(); return Answered.size() >= Sent.size(); }) && Answered == Sent, "200 kB there and back, in order");

            Client.Close();
            Check(Until([&]() { Bytes Rest; return Drain(Served, Rest) && Join->OpenStreams() == 0 && Host->OpenStreams() == 0; }),
                  "a client that closes ends the service's side");

            Client = Connected(SOCK_STREAM, Near.Service);
            Served.Close();
            Check(Until([&]() {
                      Served = Socket(accept(Service.Handle, nullptr, nullptr));
                      return Served.IsOpen();
                  }),
                  "a second connection");
            send(Served.Handle, "bye", 3, 0);
            Served.Close();
            Bytes Last;
            Check(Until([&]() { return Drain(Client, Last); }) && Last == Bytes({ 'b', 'y', 'e' }), "a service that closes: the answer, then the end");

            Service.Close();
            Client = Connected(SOCK_STREAM, Near.Service);
            Bytes Nothing;
            Check(Until([&]() { return Drain(Client, Nothing); }) && Nothing.empty(), "no service: the client's connection ends");
        }

        // Bytes for a reader that does not keep up: past its stream's, its peer's or the process's budget the stream closes
        // and its bytes leave every budget (Receive without a Pump, so nothing is written meanwhile)
        void Budgets(const Ports& Far)
        {
            Socket Service = Bound(SOCK_STREAM, Far.Service);
            Check(Service.IsOpen(), "the stand-in service listens for the budgets");
            std::deque<Packet> Sink;
            WaitLimits Small;
            Small.Stream = 8000;
            Small.Peer = 12000;
            const size_t Before = ProcessWaiting();
            Forwarder Budgeted(true, Far, Into(Sink), Small);
            Budgeted.SetOpen(true);
            const uint8_t ToService = static_cast<uint8_t>(Target::Service);
            const Bytes Chunk(1000, 7);
            const auto Message = [](Stream Kind, uint32_t Id, const uint8_t* Data, size_t Size) {
                Bytes Out(5 + Size);
                Out[0] = static_cast<uint8_t>(Kind);
                std::memcpy(Out.data() + 1, &Id, 4);
                if(Size > 0)
                    std::memcpy(Out.data() + 5, Data, Size);
                return Out;
            };
            const auto Open = [&](uint32_t Id) {
                const Bytes Opening = Message(Stream::Open, Id, &ToService, 1);
                Budgeted.Receive(TcpChannel, Opening.data(), Opening.size(), Time);
            };
            const auto Feed = [&](uint32_t Id, int Chunks) {
                const Bytes Data = Message(Stream::Data, Id, Chunk.data(), Chunk.size());
                for(int Index = 0; Index < Chunks; ++Index)
                    Budgeted.Receive(TcpChannel, Data.data(), Data.size(), Time);
            };
            Open(1);
            Feed(1, 8);
            Check(Budgeted.OpenStreams() == 1 && Budgeted.WaitingBytes() == 8000 && ProcessWaiting() == Before + 8000, "a stream at its budget stays open");
            Feed(1, 1);
            Check(Budgeted.OpenStreams() == 0 && Budgeted.Count.Overfull == 1 && Budgeted.WaitingBytes() == 0 && ProcessWaiting() == Before,
                  "one byte over the stream's budget closes it and frees its bytes");
            Open(2);
            Open(3);
            Feed(2, 7);
            Feed(3, 5);
            Check(Budgeted.OpenStreams() == 2 && Budgeted.WaitingBytes() == 12000, "two streams fill the peer's budget");
            Feed(3, 1);
            Check(Budgeted.OpenStreams() == 1 && Budgeted.Count.Overfull == 2 && Budgeted.WaitingBytes() == 7000, "over the peer's budget the stream that grows closes");
            {
                WaitLimits Tight;
                Tight.Process = Before + 7000 + 3000;
                Forwarder Other(true, Far, Into(Sink), Tight);
                Other.SetOpen(true);
                for(const uint32_t Id : { 4u, 5u })
                {
                    const Bytes Opening = Message(Stream::Open, Id, &ToService, 1);
                    Other.Receive(TcpChannel, Opening.data(), Opening.size(), Time);
                }
                const Bytes Four = Message(Stream::Data, 4, Chunk.data(), Chunk.size());
                const Bytes Five = Message(Stream::Data, 5, Chunk.data(), Chunk.size());
                Other.Receive(TcpChannel, Four.data(), Four.size(), Time);
                Other.Receive(TcpChannel, Four.data(), Four.size(), Time);
                Other.Receive(TcpChannel, Five.data(), Five.size(), Time);
                Check(Other.Count.Overfull == 0 && ProcessWaiting() == Before + 10000, "the process's budget filled by two peers");
                Other.Receive(TcpChannel, Five.data(), Five.size(), Time);
                Check(Other.Count.Overfull == 1 && Other.OpenStreams() == 1 && Other.WaitingBytes() == 2000 && ProcessWaiting() == Before + 9000,
                      "over the process's budget the growing stream closes, though its own peer is under its budget");
            }
            Check(ProcessWaiting() == Before + 7000, "a forwarder that goes gives its bytes back");
            Budgeted.SetOpen(false);
            Check(ProcessWaiting() == Before && Budgeted.WaitingBytes() == 0, "a closed link gives its bytes back");
        }

        void Viewer(const Ports& Far)
        {
            Socket Site = Bound(SOCK_STREAM, Far.Viewer);
            Check(Site.IsOpen() && Join->ViewerAt != 0, "the viewer's ports listen");
            const Socket Browser = Connected(SOCK_STREAM, Join->ViewerAt);
            Socket Served;
            Check(Until([&]() {
                      Served = Socket(accept(Site.Handle, nullptr, nullptr));
                      return Served.IsOpen();
                  }),
                  "a browser reaches the viewer's port, which differs from its own");
        }

        void Udp(const Ports& Near, const Ports& Far)
        {
            const uint16_t NearPort = Near.Last, FarPort = Far.Last;
            Socket Server = Bound(SOCK_DGRAM, FarPort);
            Check(Server.IsOpen(), "the stand-in game server binds");
            uint16_t Seen = 0;
            const auto Serve = [&]() {
                char Buffer[2048];
                sockaddr_in From = {};
                int FromSize = sizeof(From);
                const int Size = recvfrom(Server.Handle, Buffer, sizeof(Buffer), 0, reinterpret_cast<sockaddr*>(&From), &FromSize);
                if(Size > 0)
                {
                    Seen = ntohs(From.sin_port);
                    sendto(Server.Handle, Buffer, Size, 0, reinterpret_cast<const sockaddr*>(&From), FromSize);
                }
            };
            const auto RoundTrip = [&](const Socket& Client, size_t Size) {
                const std::string Out(Size, 'g');
                send(Client.Handle, Out.data(), static_cast<int>(Out.size()), 0);
                char Buffer[2048];
                return Until([&]() {
                    Serve();
                    return recv(Client.Handle, Buffer, sizeof(Buffer), 0) == static_cast<int>(Size);
                });
            };
            const Socket First = Connected(SOCK_DGRAM, NearPort);
            Check(RoundTrip(First, 1024), "a game datagram there and back");
            const uint16_t FirstSeen = Seen;
            const Socket Second = Connected(SOCK_DGRAM, NearPort);
            Check(RoundTrip(Second, MaxDatagram) && Seen != FirstSeen, "a new game socket is a new socket at the server");

            const std::string Long(MaxDatagram + 1, 'x');
            send(Second.Handle, Long.data(), static_cast<int>(Long.size()), 0);
            Check(Until([&]() { return Join->Count.TooBig == 1; }), "a datagram too long is dropped");
        }

        int Run()
        {
            Messages();
            if(!StartSockets())
            {
                std::printf("FAIL no sockets\n");
                return 1;
            }
            // High ports, away from a running service
            const Ports Near{ 47900, 47777, 47778, 47980 }, Far{ 48900, 48777, 48778, 48981 };
            ToHost.clear();
            ToJoin.clear();
            Join = std::make_unique<Forwarder>(false, Near, Into(ToHost));
            Host = std::make_unique<Forwarder>(true, Far, Into(ToJoin));
            uint16_t Busy = 0;
            if(Join->Listen(Busy))
            {
                Tcp(Near, Far);
                Udp(Near, Far);
                Viewer(Far);
                Budgets(Far);
            }
            else
            {
                std::printf("FAIL port %u is taken\n", Busy);
                ++Failed;
            }
            Join.reset();
            Host.reset();
            WSACleanup();
            std::printf(Failed ? "selftest: %d failed\n" : "selftest: passed\n", Failed);
            return Failed ? 1 : 0;
        }
    };
}
