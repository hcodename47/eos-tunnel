// seeded-tunnel: local TCP and UDP forwarding over EOS peer-to-peer.
// Sign in with a device ID, connect `join` to `host` with the join key, then forward UDP and TCP between them
// (Forward.h). A ping tracks the connection. One thread: every EOS callback
// runs inside EOS_Platform_Tick.
#include "SelfTest.h" // first: winsock2 comes before any windows.h

#include <eos_connect.h>
#include <eos_logging.h>
#include <eos_p2p.h>
#include <eos_sdk.h>

#include <timeapi.h>

#include <csignal>
#include <fstream>

using namespace tunnel;

static_assert(MaxPacket == EOS_P2P_MAX_PACKET_SIZE, "Protocol.h and the SDK disagree on the packet size");
static_assert(UdpChannel + MaxGamePorts <= 256, "the game ports do not fit the channels");

namespace
{
    constexpr size_t PingSize = 1100; // near the packet limit, above a game packet
    constexpr double HelloSeconds = 10.0;
    constexpr double RefuseSeconds = 2.0; // time for the refusal to arrive before the connection closes

    volatile std::sig_atomic_t bStop = 0;

    double Now()
    {
        return std::chrono::duration<double>(std::chrono::steady_clock::now().time_since_epoch()).count();
    }

    uint64_t NowMicroseconds()
    {
        return static_cast<uint64_t>(Now() * 1e6);
    }

    std::string IdText(EOS_ProductUserId Id)
    {
        char Buffer[EOS_PRODUCTUSERID_MAX_LENGTH + 1] = {};
        int32_t Length = sizeof(Buffer);
        return EOS_ProductUserId_ToString(Id, Buffer, &Length) == EOS_EResult::EOS_Success ? std::string(Buffer) : std::string("?");
    }

    // Enough of an id to tell peers apart in the output
    std::string Short(EOS_ProductUserId Id)
    {
        return IdText(Id).substr(0, 8);
    }

    struct Peer
    {
        EOS_ProductUserId Id = nullptr;
        bool bWelcomed = false;
        double Deadline = 0.0; // closed at this time unless welcomed
        std::shared_ptr<Forwarder> Forward; // once welcomed
        uint64_t Reported = 0;
    };

    struct Tunnel
    {
        bool bHost = false;
        size_t MaxClients = 8; // host: friends at once (max_clients)
        std::string Key;
        EOS_HPlatform Platform = nullptr;
        EOS_HConnect Connect = nullptr;
        EOS_HP2P P2P = nullptr;
        EOS_ProductUserId Local = nullptr;
        EOS_ProductUserId HostId = nullptr;
        EOS_P2P_SocketId Socket = {};
        std::vector<Peer> Peers; // the host's friends
        bool bWelcomed = false;  // join: the host took our hello
        double NextHello = 0.0;
        double NextPing = 0.0;
        uint32_t Sent = 0;
        uint32_t Received = 0;
        double RttSum = 0.0, RttMin = 1e9, RttMax = 0.0;
        int WantedPongs = 0; // join --pings n: exit 0 after n answers
        int Exit = -1;       // set to leave the loop
        Ports Carried;
        std::unique_ptr<Forwarder> Forward; // join: this PC's ports; none in a ping test
        double NextReport = 0.0;

        bool Send(EOS_ProductUserId To, const Bytes& Data, uint8_t Channel, EOS_EPacketReliability Reliability, bool bReport = true)
        {
            EOS_P2P_SendPacketOptions Options = {};
            Options.ApiVersion = EOS_P2P_SENDPACKET_API_LATEST;
            Options.LocalUserId = Local;
            Options.RemoteUserId = To;
            Options.SocketId = &Socket;
            Options.Channel = Channel;
            Options.DataLengthBytes = static_cast<uint32_t>(Data.size());
            Options.Data = Data.data();
            Options.bAllowDelayedDelivery = EOS_TRUE;
            Options.Reliability = Reliability;
            Options.bDisableAutoAcceptConnection = EOS_FALSE;
            const EOS_EResult Result = EOS_P2P_SendPacket(P2P, &Options);
            // Forwarded traffic is offered again (reliable) or dropped (unreliable) without a line each
            if(Result != EOS_EResult::EOS_Success && bReport)
                std::printf("[Tunnel] send to %s failed: %s\n", Short(To).c_str(), EOS_EResult_ToString(Result));
            return Result == EOS_EResult::EOS_Success;
        }

        void Close(EOS_ProductUserId Who)
        {
            EOS_P2P_CloseConnectionOptions Options = {};
            Options.ApiVersion = EOS_P2P_CLOSECONNECTION_API_LATEST;
            Options.LocalUserId = Local;
            Options.RemoteUserId = Who;
            Options.SocketId = &Socket;
            EOS_P2P_CloseConnection(P2P, &Options);
        }

        Forwarder::SendFn Towards(EOS_ProductUserId To)
        {
            return [this, To](uint8_t Channel, const Bytes& Data, bool bReliable) {
                return Send(To, Data, Channel, bReliable ? EOS_EPacketReliability::EOS_PR_ReliableOrdered : EOS_EPacketReliability::EOS_PR_UnreliableUnordered, false);
            };
        }

        static void Report(const char* Who, const Forwarder& Carried_)
        {
            const Counts& Total = Carried_.Count;
            std::printf("[Tunnel] %s: game datagrams %llu sent, %llu received, %llu too long; service connections %llu (%zu open, %llu closed too far behind, %zu bytes waiting)\n", Who,
                        static_cast<unsigned long long>(Total.UdpOut), static_cast<unsigned long long>(Total.UdpIn),
                        static_cast<unsigned long long>(Total.TooBig), static_cast<unsigned long long>(Total.Streams), Carried_.OpenStreams(),
                        static_cast<unsigned long long>(Total.Overfull), Carried_.WaitingBytes());
        }

        Peer* Find(EOS_ProductUserId Id)
        {
            for(Peer& Each : Peers)
                if(Each.Id == Id)
                    return &Each;
            return nullptr;
        }

        void Forget(EOS_ProductUserId Id)
        {
            Peers.erase(std::remove_if(Peers.begin(), Peers.end(), [Id](const Peer& Each) { return Each.Id == Id; }), Peers.end());
        }

        void HostPacket(EOS_ProductUserId From, uint8_t Channel, const uint8_t* Data, size_t Size)
        {
            Peer* Who = Find(From);
            if(!Who)
                return;
            if(!Who->bWelcomed)
            {
                const HelloCheck Check = Channel == ControlChannel ? CheckHello(Data, Size, Key) : HelloCheck::NotAHello;
                // A ping may overtake the hello's answer; anything else before a good hello is refused
                if(Check == HelloCheck::NotAHello)
                    return;
                if(Check == HelloCheck::Ok)
                {
                    Who->bWelcomed = true;
                    Who->Forward = std::make_shared<Forwarder>(true, Carried, Towards(From));
                    Who->Forward->SetOpen(true);
                    Send(From, Encode(Message::Welcome), ControlChannel, EOS_EPacketReliability::EOS_PR_ReliableOrdered);
                    std::printf("[Tunnel] %s joined\n", Short(From).c_str());
                }
                else
                {
                    const char* Why = Check == HelloCheck::WrongKey ? "wrong join key" : "another tunnel version";
                    Send(From, Encode(Message::Refused, Why), ControlChannel, EOS_EPacketReliability::EOS_PR_ReliableOrdered);
                    Who->Deadline = Now() + RefuseSeconds;
                    std::printf("[Tunnel] %s refused: %s\n", Short(From).c_str(), Why);
                }
                return;
            }
            // A repeated hello: the join side did not see the welcome
            if(Channel == ControlChannel)
            {
                if(CheckHello(Data, Size, Key) == HelloCheck::Ok)
                    Send(From, Encode(Message::Welcome), ControlChannel, EOS_EPacketReliability::EOS_PR_ReliableOrdered);
            }
            else if(Channel == PingChannel)
            {
                if(Size >= 13 && Data[0] == static_cast<uint8_t>(Message::Ping))
                {
                    Bytes Answer(Data, Data + Size);
                    Answer[0] = static_cast<uint8_t>(Message::Pong);
                    Send(From, Answer, PingChannel, EOS_EPacketReliability::EOS_PR_UnreliableUnordered);
                }
            }
            else
                Who->Forward->Receive(Channel, Data, Size, Now());
        }

        void JoinPacket(EOS_ProductUserId From, uint8_t Channel, const uint8_t* Data, size_t Size)
        {
            if(From != HostId || Size == 0)
                return;
            if(Channel != ControlChannel && Channel != PingChannel)
            {
                if(Forward)
                    Forward->Receive(Channel, Data, Size, Now());
                return;
            }
            const Message Type = static_cast<Message>(Data[0]);
            if(Channel == ControlChannel && Type == Message::Welcome && !bWelcomed)
            {
                bWelcomed = true;
                std::printf("[Tunnel] the host let us in\n");
                if(Forward)
                {
                    Forward->SetOpen(true);
                    std::printf("[Tunnel] ready: the game can sign in at 127.0.0.1:%u\n", Carried.Service);
                    if(Forward->ViewerAt == 80)
                        std::printf("[Tunnel] the viewer: http://127.0.0.1\n");
                    else if(Forward->ViewerAt != 0)
                        std::printf("[Tunnel] the viewer: http://127.0.0.1:%u\n", Forward->ViewerAt);
                }
            }
            else if(Channel == ControlChannel && Type == Message::Refused)
            {
                std::printf("[Tunnel] the host refused: %.*s\n", static_cast<int>(Size - 1), reinterpret_cast<const char*>(Data + 1));
                Exit = 3;
            }
            else if(Channel == PingChannel && Type == Message::Pong)
            {
                uint32_t Sequence = 0;
                uint64_t SentAt = 0;
                if(!DecodePing(Data, Size, Sequence, SentAt))
                    return;
                const double Rtt = (NowMicroseconds() - SentAt) / 1000.0;
                ++Received;
                RttSum += Rtt;
                RttMin = std::min(RttMin, Rtt);
                RttMax = std::max(RttMax, Rtt);
                // Every pong in a test; else now and then
                if(WantedPongs > 0 || Received == 1 || Received % 30 == 0)
                    std::printf("[Tunnel] pong %u: %.1f ms, %zu bytes (min %.1f, avg %.1f, max %.1f; %u of %u answered)\n",
                                Sequence, Rtt, Size, RttMin, RttSum / Received, RttMax, Received, Sent);
                if(WantedPongs > 0 && Received >= static_cast<uint32_t>(WantedPongs))
                    Exit = 0;
            }
        }

        void Receive()
        {
            uint8_t Data[EOS_P2P_MAX_PACKET_SIZE];
            for(int Count = 0; Count < 2048; ++Count)
            {
                EOS_P2P_ReceivePacketOptions Options = {};
                Options.ApiVersion = EOS_P2P_RECEIVEPACKET_API_LATEST;
                Options.LocalUserId = Local;
                Options.MaxDataSizeBytes = sizeof(Data);
                EOS_ProductUserId From = nullptr;
                EOS_P2P_SocketId FromSocket = {};
                uint8_t Channel = 0;
                uint32_t Size = 0;
                if(EOS_P2P_ReceivePacket(P2P, &Options, &From, &FromSocket, &Channel, Data, &Size) != EOS_EResult::EOS_Success)
                    return;
                if(bHost)
                    HostPacket(From, Channel, Data, Size);
                else
                    JoinPacket(From, Channel, Data, Size);
            }
        }

        void Tick()
        {
            const double Time = Now();
            if(bHost)
            {
                std::vector<EOS_ProductUserId> Late;
                for(const Peer& Each : Peers)
                    if(!Each.bWelcomed && Time > Each.Deadline)
                        Late.push_back(Each.Id);
                for(EOS_ProductUserId Id : Late)
                {
                    Close(Id);
                    Forget(Id);
                }
                const bool bReport = Time >= NextReport;
                if(bReport)
                    NextReport = Time + 30.0;
                for(Peer& Each : Peers)
                {
                    if(!Each.Forward)
                        continue;
                    Each.Forward->Pump(Time);
                    const uint64_t Moved = Each.Forward->Count.UdpOut + Each.Forward->Count.UdpIn + Each.Forward->Count.Streams;
                    // Only when something moved since the last line
                    if(bReport && Moved != Each.Reported)
                    {
                        Each.Reported = Moved;
                        Report(Short(Each.Id).c_str(), *Each.Forward);
                    }
                }
                return;
            }
            if(Forward)
            {
                Forward->Pump(Time);
                if(bWelcomed && Time >= NextReport)
                {
                    NextReport = Time + 30.0;
                    Report("traffic", *Forward);
                }
            }
            if(!bWelcomed && Time >= NextHello)
            {
                NextHello = Time + 5.0;
                std::printf("[Tunnel] calling the host %s...\n", Short(HostId).c_str());
                Send(HostId, EncodeHello(Key), ControlChannel, EOS_EPacketReliability::EOS_PR_ReliableOrdered);
            }
            if(bWelcomed && Time >= NextPing)
            {
                NextPing = Time + 1.0;
                Send(HostId, EncodePing(++Sent, NowMicroseconds(), PingSize), PingChannel, EOS_EPacketReliability::EOS_PR_UnreliableUnordered);
            }
        }
    };

    // ---- EOS callbacks

    void EOS_CALL OnLog(const EOS_LogMessage* Message)
    {
        std::printf("[EOS] %s: %s\n", Message->Category, Message->Message);
    }

    void EOS_CALL OnRequest(const EOS_P2P_OnIncomingConnectionRequestInfo* Info)
    {
        Tunnel& T = *static_cast<Tunnel*>(Info->ClientData);
        if(!T.Find(Info->RemoteUserId))
        {
            if(T.Peers.size() >= T.MaxClients)
            {
                std::printf("[Tunnel] %s ignored: %zu peers already\n", Short(Info->RemoteUserId).c_str(), T.Peers.size());
                return;
            }
            T.Peers.push_back({ Info->RemoteUserId, false, Now() + HelloSeconds, 0 });
        }
        // Accepted so its hello can arrive; the key decides whether it stays
        EOS_P2P_AcceptConnectionOptions Options = {};
        Options.ApiVersion = EOS_P2P_ACCEPTCONNECTION_API_LATEST;
        Options.LocalUserId = T.Local;
        Options.RemoteUserId = Info->RemoteUserId;
        Options.SocketId = &T.Socket;
        EOS_P2P_AcceptConnection(T.P2P, &Options);
        std::printf("[Tunnel] %s asks to connect\n", Short(Info->RemoteUserId).c_str());
    }

    void EOS_CALL OnEstablished(const EOS_P2P_OnPeerConnectionEstablishedInfo* Info)
    {
        const char* Network = Info->NetworkType == EOS_ENetworkConnectionType::EOS_NCT_DirectConnection ? "direct"
            : Info->NetworkType == EOS_ENetworkConnectionType::EOS_NCT_RelayedConnection ? "relayed" : "none";
        std::printf("[Tunnel] connected to %s: %s\n", Short(Info->RemoteUserId).c_str(), Network);
    }

    void EOS_CALL OnClosed(const EOS_P2P_OnRemoteConnectionClosedInfo* Info)
    {
        Tunnel& T = *static_cast<Tunnel*>(Info->ClientData);
        std::printf("[Tunnel] connection to %s closed (reason %d)\n", Short(Info->RemoteUserId).c_str(), static_cast<int>(Info->Reason));
        if(T.bHost)
            T.Forget(Info->RemoteUserId);
        else
        {
            T.bWelcomed = false;
            if(T.Forward)
                T.Forward->SetOpen(false);
            T.NextHello = Now() + 5.0;
        }
    }

    void EOS_CALL OnNatType(const EOS_P2P_OnQueryNATTypeCompleteInfo* Info)
    {
        const char* Names[] = { "unknown", "open", "moderate", "strict" };
        const int Type = static_cast<int>(Info->NATType);
        if(Info->ResultCode == EOS_EResult::EOS_Success && Type >= 0 && Type < 4)
            std::printf("[Tunnel] NAT type: %s\n", Names[Type]);
        else
            std::printf("[Tunnel] NAT type query failed: %s\n", EOS_EResult_ToString(Info->ResultCode));
    }

    // ---- sign in: a device ID kept by the SDK for this OS user, no account

    struct SignIn
    {
        Tunnel* T = nullptr;
        bool bDone = false;
        EOS_EResult Result = EOS_EResult::EOS_Success;
    };

    void Login(SignIn& State);

    void EOS_CALL OnCreateUser(const EOS_Connect_CreateUserCallbackInfo* Info)
    {
        SignIn& State = *static_cast<SignIn*>(Info->ClientData);
        State.Result = Info->ResultCode;
        State.T->Local = Info->LocalUserId;
        State.bDone = true;
    }

    void EOS_CALL OnLogin(const EOS_Connect_LoginCallbackInfo* Info)
    {
        SignIn& State = *static_cast<SignIn*>(Info->ClientData);
        if(Info->ResultCode == EOS_EResult::EOS_InvalidUser && Info->ContinuanceToken)
        {
            // The first time on this PC: make the product user
            EOS_Connect_CreateUserOptions Options = {};
            Options.ApiVersion = EOS_CONNECT_CREATEUSER_API_LATEST;
            Options.ContinuanceToken = Info->ContinuanceToken;
            EOS_Connect_CreateUser(State.T->Connect, &Options, &State, OnCreateUser);
            return;
        }
        State.Result = Info->ResultCode;
        if(Info->ResultCode == EOS_EResult::EOS_Success)
            State.T->Local = Info->LocalUserId;
        State.bDone = true;
    }

    void Login(SignIn& State)
    {
        EOS_Connect_Credentials Credentials = {};
        Credentials.ApiVersion = EOS_CONNECT_CREDENTIALS_API_LATEST;
        Credentials.Type = EOS_EExternalCredentialType::EOS_ECT_DEVICEID_ACCESS_TOKEN;
        EOS_Connect_UserLoginInfo Info = {};
        Info.ApiVersion = EOS_CONNECT_USERLOGININFO_API_LATEST;
        Info.DisplayName = "SeededTunnel";
        EOS_Connect_LoginOptions Options = {};
        Options.ApiVersion = EOS_CONNECT_LOGIN_API_LATEST;
        Options.Credentials = &Credentials;
        Options.UserLoginInfo = &Info;
        EOS_Connect_Login(State.T->Connect, &Options, &State, OnLogin);
    }

    void EOS_CALL OnDeviceId(const EOS_Connect_CreateDeviceIdCallbackInfo* Info)
    {
        SignIn& State = *static_cast<SignIn*>(Info->ClientData);
        // DuplicateNotAllowed: this PC has one already
        if(Info->ResultCode == EOS_EResult::EOS_Success || Info->ResultCode == EOS_EResult::EOS_DuplicateNotAllowed)
        {
            Login(State);
            return;
        }
        State.Result = Info->ResultCode;
        State.bDone = true;
    }

    SignIn RefreshState; // outlives the callback that starts it

    void EOS_CALL OnAuthExpiration(const EOS_Connect_AuthExpirationCallbackInfo* Info)
    {
        RefreshState = { static_cast<Tunnel*>(Info->ClientData) };
        Login(RefreshState);
    }

    bool Wait(Tunnel& T, const bool& bDone, double Seconds)
    {
        const double Until = Now() + Seconds;
        while(!bDone && !bStop && Now() < Until)
        {
            EOS_Platform_Tick(T.Platform);
            std::this_thread::sleep_for(std::chrono::milliseconds(10));
        }
        return bDone;
    }

    int Run(Tunnel& T, const Settings& Config)
    {
        const auto Get = [&Config](const char* Name) {
            const auto Found = Config.find(Name);
            return Found == Config.end() ? std::string() : Found->second;
        };
        const std::string ProductId = Get("product_id"), SandboxId = Get("sandbox_id"), DeploymentId = Get("deployment_id");
        const std::string ClientId = Get("client_id"), ClientSecret = Get("client_secret"), Relay = Get("relay");
        T.Key = Get("join_key");

        std::string Missing;
        for(const char* Name : { "product_id", "sandbox_id", "deployment_id", "client_id", "client_secret", "join_key" })
            if(Get(Name).empty())
                Missing += std::string(" ") + Name;
        if(!T.bHost && Get("host_id").empty())
            Missing += " host_id";
        if(!Missing.empty())
        {
            std::printf("[Tunnel] the settings lack:%s\n", Missing.c_str());
            return 2;
        }
        if(T.Key.size() < MinKeyLength)
        {
            std::printf("[Tunnel] join_key needs at least %zu characters\n", MinKeyLength);
            return 2;
        }
        if(!Relay.empty() && Relay != "allow" && Relay != "force" && Relay != "none")
        {
            std::printf("[Tunnel] relay is allow, force or none\n");
            return 2;
        }

        if(!ParsePorts(Get("service_port"), Get("game_ports"), T.Carried))
        {
            std::printf("[Tunnel] service_port is a port, game_ports a range of at most %zu, as 7777-7808\n", MaxGamePorts);
            return 2;
        }
        const std::string Clients = Get("max_clients");
        if(!Clients.empty())
        {
            uint16_t Wanted = 0;
            if(!ParsePort(Clients, Wanted) || Wanted > EOS_P2P_MAX_CONNECTIONS)
            {
                std::printf("[Tunnel] max_clients is 1 to %d\n", EOS_P2P_MAX_CONNECTIONS);
                return 2;
            }
            T.MaxClients = Wanted;
        }
        const std::string ViewerPort = Get(T.bHost ? "viewer_port" : "viewer_local_port");
        if(!ViewerPort.empty() && !ParsePort(ViewerPort, T.Carried.Viewer))
        {
            std::printf("[Tunnel] viewer_port and viewer_local_port are ports, or empty for no viewer\n");
            return 2;
        }
        if(!StartSockets())
        {
            std::printf("[Tunnel] no network sockets\n");
            return 1;
        }
        // A ping test carries nothing, so it can run beside a service on this PC
        if(!T.bHost && T.WantedPongs == 0)
        {
            T.Forward = std::make_unique<Forwarder>(false, T.Carried, [&T](uint8_t Channel, const Bytes& Data, bool bReliable) {
                return T.Towards(T.HostId)(Channel, Data, bReliable);
            });
            uint16_t Busy = 0;
            if(!T.Forward->Listen(Busy))
            {
                std::printf("[Tunnel] port %u is taken on this PC (a service, a game server or another tunnel?)\n", Busy);
                return 2;
            }
            if(T.Carried.Viewer != 0 && T.Forward->ViewerAt == 0)
                std::printf("[Tunnel] no port free for the viewer\n");
        }

        EOS_InitializeOptions Init = {};
        Init.ApiVersion = EOS_INITIALIZE_API_LATEST;
        Init.ProductName = "SeededTunnel";
        Init.ProductVersion = "0.1";
        EOS_EResult Result = EOS_Initialize(&Init);
        if(Result != EOS_EResult::EOS_Success)
        {
            std::printf("[Tunnel] EOS_Initialize failed: %s\n", EOS_EResult_ToString(Result));
            return 1;
        }
        EOS_Logging_SetCallback(OnLog);
        EOS_Logging_SetLogLevel(EOS_ELogCategory::EOS_LC_ALL_CATEGORIES, EOS_ELogLevel::EOS_LOG_Warning);

        EOS_Platform_Options Platform = {};
        Platform.ApiVersion = EOS_PLATFORM_OPTIONS_API_LATEST;
        Platform.ProductId = ProductId.c_str();
        Platform.SandboxId = SandboxId.c_str();
        Platform.DeploymentId = DeploymentId.c_str();
        Platform.ClientCredentials.ClientId = ClientId.c_str();
        Platform.ClientCredentials.ClientSecret = ClientSecret.c_str();
        Platform.bIsServer = EOS_FALSE;
        Platform.Flags = EOS_PF_DISABLE_OVERLAY;
        T.Platform = EOS_Platform_Create(&Platform);
        if(!T.Platform)
        {
            std::printf("[Tunnel] EOS_Platform_Create failed: check the ids and the client secret\n");
            EOS_Shutdown();
            return 1;
        }
        T.Connect = EOS_Platform_GetConnectInterface(T.Platform);
        T.P2P = EOS_Platform_GetP2PInterface(T.Platform);

        const auto Leave = [&T](int Code) {
            EOS_Platform_Release(T.Platform);
            EOS_Shutdown();
            return Code;
        };

        std::printf("[Tunnel] signing in...\n");
        SignIn State{ &T };
        EOS_Connect_CreateDeviceIdOptions Device = {};
        Device.ApiVersion = EOS_CONNECT_CREATEDEVICEID_API_LATEST;
        Device.DeviceModel = "PC";
        EOS_Connect_CreateDeviceId(T.Connect, &Device, &State, OnDeviceId);
        if(!Wait(T, State.bDone, 30.0) || State.Result != EOS_EResult::EOS_Success || !T.Local)
        {
            std::printf("[Tunnel] sign-in failed: %s\n", State.bDone ? EOS_EResult_ToString(State.Result) : "no answer in 30 s");
            return Leave(1);
        }

        T.Socket.ApiVersion = EOS_P2P_SOCKETID_API_LATEST;
        std::snprintf(T.Socket.SocketName, sizeof(T.Socket.SocketName), "%s", "SeededTunnel");

        EOS_Connect_AddNotifyAuthExpirationOptions Expiration = {};
        Expiration.ApiVersion = EOS_CONNECT_ADDNOTIFYAUTHEXPIRATION_API_LATEST;
        EOS_Connect_AddNotifyAuthExpiration(T.Connect, &Expiration, &T, OnAuthExpiration);

        EOS_P2P_SetRelayControlOptions RelayOptions = {};
        RelayOptions.ApiVersion = EOS_P2P_SETRELAYCONTROL_API_LATEST;
        RelayOptions.RelayControl = Relay == "force" ? EOS_ERelayControl::EOS_RC_ForceRelays
            : Relay == "none" ? EOS_ERelayControl::EOS_RC_NoRelays : EOS_ERelayControl::EOS_RC_AllowRelays;
        EOS_P2P_SetRelayControl(T.P2P, &RelayOptions);

        EOS_P2P_AddNotifyPeerConnectionEstablishedOptions Established = {};
        Established.ApiVersion = EOS_P2P_ADDNOTIFYPEERCONNECTIONESTABLISHED_API_LATEST;
        Established.LocalUserId = T.Local;
        Established.SocketId = &T.Socket;
        EOS_P2P_AddNotifyPeerConnectionEstablished(T.P2P, &Established, &T, OnEstablished);

        EOS_P2P_AddNotifyPeerConnectionClosedOptions Closed = {};
        Closed.ApiVersion = EOS_P2P_ADDNOTIFYPEERCONNECTIONCLOSED_API_LATEST;
        Closed.LocalUserId = T.Local;
        Closed.SocketId = &T.Socket;
        EOS_P2P_AddNotifyPeerConnectionClosed(T.P2P, &Closed, &T, OnClosed);

        EOS_P2P_QueryNATTypeOptions Nat = {};
        Nat.ApiVersion = EOS_P2P_QUERYNATTYPE_API_LATEST;
        EOS_P2P_QueryNATType(T.P2P, &Nat, nullptr, OnNatType);

        if(T.bHost)
        {
            EOS_P2P_AddNotifyPeerConnectionRequestOptions Requests = {};
            Requests.ApiVersion = EOS_P2P_ADDNOTIFYPEERCONNECTIONREQUEST_API_LATEST;
            Requests.LocalUserId = T.Local;
            Requests.SocketId = &T.Socket;
            EOS_P2P_AddNotifyPeerConnectionRequest(T.P2P, &Requests, &T, OnRequest);
            std::printf("[Tunnel] hosting up to %zu friends. The join side's settings need:\n\n    host_id = %s\n\n", T.MaxClients, IdText(T.Local).c_str());
        }
        else
        {
            T.HostId = EOS_ProductUserId_FromString(Get("host_id").c_str());
            if(!EOS_ProductUserId_IsValid(T.HostId))
            {
                std::printf("[Tunnel] host_id is not a user id\n");
                return Leave(2);
            }
        }

        // Windows sleeps in steps of about 16 ms otherwise, which would add to every packet's way
        timeBeginPeriod(1);
        const double Started = Now();
        while(!bStop && T.Exit < 0)
        {
            EOS_Platform_Tick(T.Platform);
            T.Receive();
            T.Tick();
            // A test run gives up after a minute beyond its pings
            if(!T.bHost && T.WantedPongs > 0 && Now() - Started > 60.0 + T.WantedPongs)
            {
                std::printf("[Tunnel] gave up: %u of %d answers\n", T.Received, T.WantedPongs);
                T.Exit = 4;
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }
        timeEndPeriod(1);

        if(T.bHost)
            for(const Peer& Each : T.Peers)
                T.Close(Each.Id);
        else
            T.Close(T.HostId);
        for(int Count = 0; Count < 20; ++Count)
        {
            EOS_Platform_Tick(T.Platform);
            std::this_thread::sleep_for(std::chrono::milliseconds(10));
        }
        return Leave(T.Exit < 0 ? 0 : T.Exit);
    }

    int Usage()
    {
        std::printf("seeded-tunnel host | join | selftest\n"
                    "  --config <file>   settings file (default: tunnel.ini beside the program)\n"
                    "  --pings <n>       join: exit 0 after n answered pings, 4 if they do not arrive\n");
        return 2;
    }
}

int main(int Count, char** Arguments)
{
    // Unbuffered, so the output shows at once when it is redirected
    std::setvbuf(stdout, nullptr, _IONBF, 0);
    if(Count < 2)
        return Usage();
    const std::string Mode = Arguments[1];
    if(Mode == "selftest")
        return SelfTest().Run();
    if(Mode != "host" && Mode != "join")
        return Usage();

    std::string ConfigPath = Arguments[0];
    ConfigPath = ConfigPath.substr(0, ConfigPath.find_last_of("\\/") + 1) + "tunnel.ini";
    Tunnel T;
    T.bHost = Mode == "host";
    for(int Index = 2; Index + 1 < Count; Index += 2)
    {
        const std::string Flag = Arguments[Index];
        if(Flag == "--config")
            ConfigPath = Arguments[Index + 1];
        else if(Flag == "--pings")
            T.WantedPongs = std::atoi(Arguments[Index + 1]);
        else
            return Usage();
    }
    if(Count % 2 != 0)
        return Usage();

    std::ifstream File(ConfigPath, std::ios::binary);
    if(!File)
    {
        std::printf("[Tunnel] cannot open settings file %s\n", ConfigPath.c_str());
        return 2;
    }
    std::ostringstream Text;
    Text << File.rdbuf();
    const Settings Config = ParseSettings(Text.str());

    std::signal(SIGINT, [](int) { bStop = 1; });
    return Run(T, Config);
}
