#include "Net/Net.h"

#include <enet/enet.h>

#include <algorithm>
#include <array>
#include <charconv>
#include <cstdio>

namespace Net
{
namespace
{
constexpr size_t ChannelCount = 2;
// Spare ENet peer slots past MaxPeers so a full host can accept a latecomer long enough to send Refused.
constexpr size_t RefusalPeerSlots = 4;
// How long Close waits for the goodbyes to go out.
constexpr uint32_t CloseMilliseconds = 200;

int ENetUsers = 0;

bool AcquireENet()
{
    if (ENetUsers == 0 && enet_initialize() != 0)
    {
        std::fprintf(stderr, "Cannot start the network (enet_initialize)\n");
        return false;
    }

    ++ENetUsers;
    return true;
}

void ReleaseENet()
{
    if (--ENetUsers == 0)
    {
        enet_deinitialize();
    }
}
}

struct FEndpoint::FState
{
    ENetHost* Host = nullptr;
    bool bHost = false;
    bool bAcquired = false;
    std::vector<ENetPeer*> Peers;
    uint32_t NextPeer = 1;

    uint32_t IdOf(ENetPeer* const Peer)
    {
        if (Peer->data == nullptr)
        {
            Peer->data = reinterpret_cast<void*>(uintptr_t(NextPeer++));
            Peers.push_back(Peer);
        }

        return uint32_t(reinterpret_cast<uintptr_t>(Peer->data));
    }

    ENetPeer* PeerOf(const uint32_t Id) const
    {
        for (ENetPeer* const Peer : Peers)
        {
            if (uint32_t(reinterpret_cast<uintptr_t>(Peer->data)) == Id)
            {
                return Peer;
            }
        }

        return nullptr;
    }
};

FEndpoint::FEndpoint() : State(std::make_unique<FState>()) {}

FEndpoint::~FEndpoint()
{
    Close();
}

bool FEndpoint::Host(const uint16_t Port)
{
    Close();
    State->bAcquired = AcquireENet();
    if (!State->bAcquired)
    {
        return false;
    }

    ENetAddress Address{};
    Address.host = ENET_HOST_ANY;
    Address.port = Port;
    State->Host = enet_host_create(&Address, MaxPeers + RefusalPeerSlots, ChannelCount, 0, 0);
    if (!State->Host)
    {
        std::fprintf(stderr, "Cannot listen on UDP port %u\n", unsigned(Port));
        Close();
        return false;
    }

    // The host only receives small Hello, Ship and Pause packets; cap packet size so a peer cannot force multi-MB allocations.
    constexpr size_t MaxHostPacketBytes = 16u << 10;
    State->Host->maximumPacketSize = MaxHostPacketBytes;
    State->bHost = true;
    return true;
}

bool FEndpoint::Connect(const std::string_view Address, const uint16_t Port)
{
    Close();
    State->bAcquired = AcquireENet();
    if (!State->bAcquired)
    {
        return false;
    }

    State->Host = enet_host_create(nullptr, 1, ChannelCount, 0, 0);
    if (!State->Host)
    {
        Close();
        return false;
    }

    ENetAddress Target{};
    const std::string Name(Address);
    if (enet_address_set_host(&Target, Name.c_str()) != 0)
    {
        std::fprintf(stderr, "Cannot resolve %s\n", Name.c_str());
        Close();
        return false;
    }

    Target.port = Port;
    ENetPeer* const Peer = enet_host_connect(State->Host, &Target, ChannelCount, 0);
    if (!Peer)
    {
        Close();
        return false;
    }

    State->IdOf(Peer);
    return true;
}

std::vector<FEvent> FEndpoint::Poll()
{
    std::vector<FEvent> Events;
    if (!State->Host)
    {
        return Events;
    }

    ENetEvent Event{};
    while (enet_host_service(State->Host, &Event, 0) > 0)
    {
        switch (Event.type)
        {
            case ENET_EVENT_TYPE_CONNECT:
                Events.push_back({ .Kind = EEventKind::Connected, .Peer = State->IdOf(Event.peer) });
                break;
            case ENET_EVENT_TYPE_DISCONNECT:
            {
                const uint32_t Id = State->IdOf(Event.peer);
                std::erase(State->Peers, Event.peer);
                Event.peer->data = nullptr;
                Events.push_back({ .Kind = EEventKind::Disconnected, .Peer = Id });
                break;
        }
        case ENET_EVENT_TYPE_RECEIVE:
        {
            FEvent Received{ .Kind = EEventKind::Received, .Peer = State->IdOf(Event.peer) };
            Received.Bytes.assign(Event.packet->data, Event.packet->data + Event.packet->dataLength);
            enet_packet_destroy(Event.packet);
            Events.push_back(std::move(Received));
            break;
        }
        default:
            break;
        }
    }

    return Events;
}

namespace
{
// ENet sends the fragments of a packet over the MTU reliably unless told otherwise, which would queue a large snapshot behind lost packets; a lost fragment now drops only that snapshot.
constexpr uint32_t PacketFlags(const EChannel Channel)
{
    return Channel == EChannel::Reliable ? ENET_PACKET_FLAG_RELIABLE : ENET_PACKET_FLAG_UNRELIABLE_FRAGMENT;
}
}

void FEndpoint::Send(const uint32_t Peer, const std::span<const uint8_t> Bytes, const EChannel Channel)
{
    ENetPeer* const Target = State->Host ? State->PeerOf(Peer) : nullptr;
    if (!Target)
    {
        return;
    }

    if (ENetPacket* const Packet = enet_packet_create(Bytes.data(), Bytes.size(), PacketFlags(Channel)))
    {
        if (enet_peer_send(Target, uint8_t(Channel), Packet) < 0)
        {
            enet_packet_destroy(Packet);
        }
    }
}

void FEndpoint::SendToAll(const std::span<const uint8_t> Bytes, const EChannel Channel)
{
    if (!State->Host)
    {
        return;
    }

    if (ENetPacket* const Packet = enet_packet_create(Bytes.data(), Bytes.size(), PacketFlags(Channel)))
    {
        enet_host_broadcast(State->Host, uint8_t(Channel), Packet);
    }
}

void FEndpoint::Flush()
{
    if (State->Host)
    {
        enet_host_flush(State->Host);
    }
}

void FEndpoint::Disconnect(const uint32_t Peer)
{
    ENetPeer* const Target = State->Host ? State->PeerOf(Peer) : nullptr;
    if (Target)
    {
        enet_peer_disconnect_later(Target, 0);
    }
}

void FEndpoint::Close()
{
    if (State->Host)
    {
        for (ENetPeer* const Peer : State->Peers)
        {
            enet_peer_disconnect(Peer, 0);
        }

        // The goodbyes go out with the next services, until every peer has answered or the time is up; the host then forgets the peers.
        // A one-millisecond wait can last a whole timer tick, some 16 ms on Windows, so the time is read rather than the waits counted.
        size_t Answering = State->Peers.size();
        const enet_uint32 Start = enet_time_get();
        ENetEvent Event{};
        while (Answering > 0 && enet_time_get() - Start < CloseMilliseconds && enet_host_service(State->Host, &Event, 1) >= 0)
        {
            if (Event.type == ENET_EVENT_TYPE_RECEIVE)
            {
                enet_packet_destroy(Event.packet);
            }

            if (Event.type == ENET_EVENT_TYPE_DISCONNECT && Answering > 0)
            {
                --Answering;
            }
        }

        enet_host_destroy(State->Host);
        State->Host = nullptr;
    }

    State->Peers.clear();
    State->bHost = false;
    if (State->bAcquired)
    {
        ReleaseENet();
        State->bAcquired = false;
    }
}

namespace
{
constexpr std::string_view Question = "VYRUZ?";
constexpr std::string_view Reply = "VYRUZ!";
constexpr uint32_t AskMilliseconds = 1000;
constexpr uint32_t HostExpireMilliseconds = 5000;
constexpr size_t MaxDatagram = 256;
constexpr size_t MaxPolledDatagrams = 32;
constexpr size_t MaxFoundGames = 32;
constexpr size_t MaxDiscoveryNameBytes = 40;
constexpr size_t IpBufferBytes = 64;
constexpr std::intptr_t InvalidSocketValue = -1;

ENetSocket SocketOf(const std::intptr_t Socket)
{
    return Socket == InvalidSocketValue ? ENET_SOCKET_NULL : ENetSocket(Socket);
}

std::string CleanDiscoveryName(const std::string_view Raw)
{
    std::string Out;
    Out.reserve(std::min(Raw.size(), MaxDiscoveryNameBytes));
    for (const char Ch : Raw)
    {
        if (Out.size() >= MaxDiscoveryNameBytes)
        {
            break;
        }

        if (static_cast<unsigned char>(Ch) >= 0x20 && Ch != 0x7f)
        {
            Out.push_back(Ch);
        }
    }

    return Out;
}
}

FDiscovery::~FDiscovery()
{
    Close();
}

void FDiscovery::Close()
{
    if (Socket != InvalidSocket)
    {
        enet_socket_destroy(SocketOf(Socket));
        Socket = InvalidSocket;
    }

    if (bAcquired)
    {
        ReleaseENet();
        bAcquired = false;
    }
}

bool FDiscovery::Answer(const std::string_view HostName)
{
    Close();
    bAcquired = AcquireENet();
    const ENetSocket Created = bAcquired ? enet_socket_create(ENET_SOCKET_TYPE_DATAGRAM) : ENET_SOCKET_NULL;
    if (Created == ENET_SOCKET_NULL)
    {
        return false;
    }

    Socket = std::intptr_t(Created);
    enet_socket_set_option(Created, ENET_SOCKOPT_NONBLOCK, 1);
    enet_socket_set_option(Created, ENET_SOCKOPT_REUSEADDR, 1);
    ENetAddress Address{};
    Address.host = ENET_HOST_ANY;
    Address.port = DiscoveryPort;
    if (enet_socket_bind(Created, &Address) != 0)
    {
        std::fprintf(stderr, "Cannot answer LAN searches on UDP port %u\n", unsigned(DiscoveryPort));
        Close();
        return false;
    }

    bAnswering = true;
    Name = std::string(HostName);
    return true;
}

bool FDiscovery::Search()
{
    Close();
    bAcquired = AcquireENet();
    const ENetSocket Created = bAcquired ? enet_socket_create(ENET_SOCKET_TYPE_DATAGRAM) : ENET_SOCKET_NULL;
    if (Created == ENET_SOCKET_NULL)
    {
        return false;
    }

    Socket = std::intptr_t(Created);
    enet_socket_set_option(Created, ENET_SOCKOPT_NONBLOCK, 1);
    enet_socket_set_option(Created, ENET_SOCKOPT_BROADCAST, 1);
    ENetAddress Address{};
    Address.host = ENET_HOST_ANY;
    Address.port = ENET_PORT_ANY;
    enet_socket_bind(Created, &Address);
    bAnswering = false;
    bAsked = false;
    Found.clear();
    FoundAt.clear();
    return true;
}

void FDiscovery::Poll(const uint32_t NowMilliseconds)
{
    if (Socket == InvalidSocket)
    {
        return;
    }

    const ENetSocket Open = SocketOf(Socket);
    if (!bAnswering && (!bAsked || NowMilliseconds - AskedAt >= AskMilliseconds))
    {
        bAsked = true;
        AskedAt = NowMilliseconds;
        ENetAddress Everyone{};
        Everyone.host = ENET_HOST_BROADCAST;
        Everyone.port = DiscoveryPort;
        ENetBuffer Buffer{};
        Buffer.data = const_cast<char*>(Question.data());
        Buffer.dataLength = Question.size();
        enet_socket_send(Open, &Everyone, &Buffer, 1);
    }

    std::array<char, MaxDatagram> Received{};
    for (size_t Count = 0; Count < MaxPolledDatagrams; ++Count)
    {
        ENetAddress From{};
        ENetBuffer Buffer{};
        Buffer.data = Received.data();
        Buffer.dataLength = Received.size();
        const int Length = enet_socket_receive(Open, &From, &Buffer, 1);
        if (Length <= 0)
        {
            break;
        }

        const std::string_view Datagram(Received.data(), size_t(Length));
        if (bAnswering && !bMuted && Datagram == Question)
        {
            const std::string Text = std::string(Reply) + Name;
            ENetBuffer Response{};
            Response.data = const_cast<char*>(Text.data());
            Response.dataLength = Text.size();
            enet_socket_send(Open, &From, &Response, 1);
        }
        else if (!bAnswering && Datagram.starts_with(Reply))
        {
            std::array<char, IpBufferBytes> Ip{};
            if (enet_address_get_host_ip(&From, Ip.data(), Ip.size()) == 0)
            {
                const std::string Addr(Ip.data());
                const std::string HostName = CleanDiscoveryName(Datagram.substr(Reply.size()));
                const auto Existing = std::ranges::find(Found, Addr, &FFoundGame::Address);

                if (Existing != Found.end())
                {
                    const size_t Index = size_t(Existing - Found.begin());
                    Existing->Name = HostName;
                    FoundAt[Index] = NowMilliseconds;
                }
                else if (Found.size() < MaxFoundGames)
                {
                    Found.push_back({ .Address = Addr, .Name = HostName });
                    FoundAt.push_back(NowMilliseconds);
                }
            }
        }
    }

    if (!bAnswering)
    {
        for (size_t Index = Found.size(); Index-- > 0;)
        {
            if (NowMilliseconds - FoundAt[Index] >= HostExpireMilliseconds)
            {
                Found.erase(Found.begin() + std::ptrdiff_t(Index));
                FoundAt.erase(FoundAt.begin() + std::ptrdiff_t(Index));
            }
        }
    }
}

void FWriter::PutString(const std::string_view Text, const uint32_t MaxBytes)
{
    const uint32_t Size = uint32_t(std::min<size_t>(Text.size(), MaxBytes));
    Put(Size);
    Bytes.insert(Bytes.end(), Text.begin(), Text.begin() + Size);
}

std::string FReader::GetString(const uint32_t MaxBytes)
{
    const uint32_t Size = Get<uint32_t>();
    if (Size > MaxBytes || At + Size > Bytes.size())
    {
        bFailed = true;
        return {};
    }

    std::string Text(reinterpret_cast<const char*>(Bytes.data() + At), Size);
    At += Size;
    return Text;
}

std::optional<std::pair<std::string, uint16_t>> ParseAddress(const std::string_view Text)
{
    if (Text.empty())
    {
        return std::nullopt;
    }

    const size_t Colon = Text.rfind(':');
    if (Colon == std::string_view::npos)
    {
        return std::pair(std::string(Text), DefaultPort);
    }

    uint16_t Port = 0;
    const std::string_view PortText = Text.substr(Colon + 1);
    const auto [End, Error] = std::from_chars(PortText.data(), PortText.data() + PortText.size(), Port);

    if (Colon == 0 || Error != std::errc{} || End != PortText.data() + PortText.size() || Port == 0)
    {
        return std::nullopt;
    }

    return std::pair(std::string(Text.substr(0, Colon)), Port);
}
}
