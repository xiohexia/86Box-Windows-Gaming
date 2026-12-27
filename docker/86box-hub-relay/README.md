# 86Box-hub Zero-Knowledge Relay (Docker + Tailscale Funnel)

Host your own **free, zero-port-forward** Rendezvous & Encrypted Relay server on Docker Desktop (or any Linux box) using Tailscale Funnel.

### Why This Is Great
- **Zero Tailscale required for friends:** Friends do **not** need Tailscale installed, an account, or router port-forwarding — they just paste your `86hub://v2:...` invite into 86Box.
- **Direct P2P first, encrypted relay fallback:** Both sides discover their public UDP `IP:port` via STUN and exchange endpoints over your `wss://` Funnel URL to **UDP hole-punch directly peer-to-peer** (~85–90% of connections). If strict Symmetric NAT or Starlink/CGNAT blocks UDP hole-punching, traffic seamlessly falls back to the WSS relay — and automatically upgrades to Direct P2P if a hole opens.
- **Zero-knowledge privacy:** The relay only sees a random 64-bit `room_id` and **ChaCha20-Poly1305 AEAD ciphertext**. It never sees the room key and cannot decrypt or inject LAN frames.

### 2-Minute Setup (Docker Desktop + Tailscale Funnel)
1. Enable **HTTPS Certificates** and **Funnel** in your Tailscale admin console (just like a `tailscale serve` / Funnel web app).
2. Copy `.env.example` to `.env` and set `TS_AUTHKEY`:
   ```bash
   cp .env.example .env
   ```
3. Start the stack:
   ```bash
   docker compose up -d --build
   ```
4. Check your public Funnel URL:
   ```bash
   docker exec 86box-hub-tailscale tailscale funnel status
   ```
   You'll see `https://86box-relay.<your-tailnet>.ts.net`.
5. In 86Box → **Virtual Hub** → set Host Mode to **Internet — On-Demand (Auto NAT + Hole-Punch + Relay)**, paste:
   ```
   wss://86box-relay.<your-tailnet>.ts.net
   ```
   into **Relay Server URL**, and click **Launch Hub & Connect**. Share the copied `86hub://v2:...` invite with friends!

### Alternative: Direct UDP VPS (No Tailscale)
If you already have a Linux VPS with UDP port `8087` open, you can run the binary directly without Docker/Tailscale:
```bash
./86Box-hub --relay --port 8087 --ws-port 8080
```
Then use `udp://your-vps.example.com:8087` as your Relay Server URL in 86Box.
