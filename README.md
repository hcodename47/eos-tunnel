# Tunnel

A Windows x64 helper for reaching a friend's locally hosted game or service over Epic Online Services (EOS) peer-to-peer. It grew out of a game that needed both an HTTP service and UDP game servers reachable from another network. The application being forwarded can use ordinary TCP and UDP sockets.

## How it works

The two copies of `tunnel` sign in to the same EOS deployment with EOS Connect Device ID. The joining copy connects to the host's EOS Product User ID and presents a shared join key. EOS can connect directly or use its relay, so the host typically needs no inbound router port forwarding.

The joining copy listens on IPv4 loopback. The host connects to its own IPv4 loopback on the configured ports. The primary TCP service and optional second TCP service use reliable, ordered EOS messages. UDP datagrams use unreliable channels, with one channel per configured port. Traffic counters and direct/relay status are printed in the terminal. Use the same release on both PCs so they use the same EOS socket name.

```text
client app -> 127.0.0.1 on joining PC -> EOS P2P -> 127.0.0.1 on host PC -> hosted app
```

Use a dedicated EOS client policy with only the permissions the tunnel needs. Anyone given the runtime config can read its EOS client credentials and join key. Give configs only to trusted peers, keep them out of source control, and retain the forwarded application's own authentication.

## Build

Install CMake 3.20+, Visual Studio 2022 with Desktop development with C++, and the Windows EOS SDK from the [Epic Developer Portal](https://dev.epicgames.com/portal/). The SDK directory passed below contains `Include`, `Lib`, and `Bin`. A compatible SDK from an Unreal Engine checkout also works as a build input. Unreal Engine itself is unnecessary.

```powershell
cmake -S . -B build -G "Visual Studio 17 2022" -A x64 -DEOS_SDK_DIR="C:/path/to/EOS/SDK"
cmake --build build --config Release
ctest --test-dir build -C Release --output-on-failure
```

The build places `tunnel.exe` and its EOS DLL in `build/Release`. The self-test covers message framing and local TCP and UDP forwarding without signing in to EOS. The SDK and runtime config are supplied separately.

## Set up two PCs

1. In the Epic Developer Portal, create or select a product, sandbox and deployment. Create a client with a policy that allows Peer-to-Peer with a user required. The tunnel uses EOS Connect Device ID, so players use no Epic account sign-in screen.
2. On each PC, run `Copy-Item .\tunnel.example.ini .\tunnel.ini` and fill in `product_id`, `sandbox_id`, `deployment_id`, `client_id`, `client_secret` and the same randomly generated `join_key`. Use a long key, such as 32 random characters. Match the service and game ports on both PCs. Config is read at runtime. Use `--config` with a path or put `tunnel.ini` next to the executable.
3. Start the application on the host PC's configured loopback ports, then open `start-host.cmd`. Copy the `host_id` printed by the host into the joining PC's config.
4. On the joining PC, open `start-client.cmd`. Wait for `ready`, then point the client application at `127.0.0.1:<port>`. When a game service returns an address for a separate game server, configure it to advertise loopback and the matching forwarded UDP port. Keep the tunnel running during use.

Place `tunnel.ini` beside the launchers. They find `tunnel.exe` beside themselves or in `build/Release`, where CMake puts it. Keep the EOS DLL beside the executable.

On Linux, use `./start-host.sh` or `./start-client.sh`. The current Windows build needs Wine. Copy the Windows executable and its EOS DLL from a Windows build and use the same local config setup. The scripts can also launch an executable named `tunnel` beside them if you supply a native build. This repository currently builds for Windows only. Live EOS operation under Wine has yet to be verified.

| Setting | Purpose |
| --- | --- |
| `service_port` | Primary TCP port on both PCs. Defaults to `7900`. |
| `game_ports` | Inclusive UDP port range on both PCs. Defaults to `7777-7808`. A single port is written as a range with equal ends. |
| `viewer_port` / `viewer_local_port` | Optional second TCP service. Set the former to the host's app port and the latter to the joiner's listening port. Leave both blank to disable it. If the local port is busy, check the printed fallback port. |
| `relay` | `allow` for direct or relayed connections, `force` to test the relay, `none` for direct connections only. |
| `max_clients` | Host capacity, default `8`, bounded by the EOS SDK connection limit. |

### Test the EOS connection first

```powershell
.\build\Release\tunnel.exe join --config .\tunnel.ini --pings 30
```

Ping mode uses the EOS connection without opening the joiner's forwarding listeners. Success prints 30 replies and exits with code 0. Test with two PCs, ideally on different networks. Instances under one Windows user on the same PC share a Device ID. If ordinary join fails to bind a local port, stop the local process already using that port or change the port configuration on both PCs.
