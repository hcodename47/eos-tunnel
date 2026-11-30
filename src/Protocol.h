// Tunnel settings and wire messages.
// No sockets and no EOS, so `seeded-tunnel selftest` covers them.
#pragma once

#include <cstdint>
#include <cstring>
#include <map>
#include <sstream>
#include <string>
#include <vector>

namespace tunnel
{
    constexpr uint8_t ProtocolVersion = 3; // 2: forwarding (Forward.h); 3: the Viewer's connections
    constexpr size_t MaxPacket = 1170; // EOS_P2P_MAX_PACKET_SIZE, checked in main.cpp
    constexpr size_t MinKeyLength = 8;

    // EOS channels
    constexpr uint8_t ControlChannel = 0; // reliable, ordered
    constexpr uint8_t PingChannel = 1;    // unreliable, like game traffic

    enum class Message : uint8_t { Hello = 1, Welcome = 2, Refused = 3, Ping = 4, Pong = 5 };

    using Bytes = std::vector<uint8_t>;
    using Settings = std::map<std::string, std::string>;

    inline std::string Trim(const std::string& Text)
    {
        const size_t First = Text.find_first_not_of(" \t\r\n");
        if(First == std::string::npos)
            return {};
        return Text.substr(First, Text.find_last_not_of(" \t\r\n") - First + 1);
    }

    // key = value lines; # starts a comment line
    inline Settings ParseSettings(const std::string& Text)
    {
        Settings Out;
        std::istringstream Lines(Text.rfind("\xEF\xBB\xBF", 0) == 0 ? Text.substr(3) : Text);
        std::string Line;
        while(std::getline(Lines, Line))
        {
            Line = Trim(Line);
            const size_t Equals = Line.find('=');
            if(Line.empty() || Line[0] == '#' || Equals == std::string::npos)
                continue;
            Out[Trim(Line.substr(0, Equals))] = Trim(Line.substr(Equals + 1));
        }
        return Out;
    }

    // The first byte is the message type
    inline Bytes Encode(Message Type, const std::string& Body = {})
    {
        Bytes Out{ static_cast<uint8_t>(Type) };
        Out.insert(Out.end(), Body.begin(), Body.end());
        return Out;
    }

    inline Bytes EncodeHello(const std::string& Key)
    {
        return Encode(Message::Hello, "SWT" + std::string(1, static_cast<char>(ProtocolVersion)) + Key);
    }

    enum class HelloCheck { Ok, NotAHello, OtherVersion, WrongKey };

    inline HelloCheck CheckHello(const uint8_t* Data, size_t Size, const std::string& Key)
    {
        if(Size < 5 || Data[0] != static_cast<uint8_t>(Message::Hello) || std::memcmp(Data + 1, "SWT", 3) != 0)
            return HelloCheck::NotAHello;
        if(Data[4] != ProtocolVersion)
            return HelloCheck::OtherVersion;
        // The whole key is compared, so the time does not tell how much of it was right
        const size_t Length = Size - 5;
        unsigned Difference = Length == Key.size() ? 0u : 1u;
        for(size_t Index = 0; Index < Key.size(); ++Index)
            Difference |= static_cast<unsigned>(Index < Length ? Data[5 + Index] : 0) ^ static_cast<uint8_t>(Key[Index]);
        return Difference == 0 ? HelloCheck::Ok : HelloCheck::WrongKey;
    }

    // A ping carries its number and send time, padded to Size bytes to prove that packets of that size arrive
    inline Bytes EncodePing(uint32_t Sequence, uint64_t SentMicroseconds, size_t Size)
    {
        Bytes Out(Size < 13 ? 13 : Size, 0);
        Out[0] = static_cast<uint8_t>(Message::Ping);
        std::memcpy(Out.data() + 1, &Sequence, 4);
        std::memcpy(Out.data() + 5, &SentMicroseconds, 8);
        return Out;
    }

    inline bool DecodePing(const uint8_t* Data, size_t Size, uint32_t& Sequence, uint64_t& SentMicroseconds)
    {
        if(Size < 13)
            return false;
        std::memcpy(&Sequence, Data + 1, 4);
        std::memcpy(&SentMicroseconds, Data + 5, 8);
        return true;
    }
}
