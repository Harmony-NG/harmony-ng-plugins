# OPPO / Magnetar Blu-ray IP Control (`oppo-bluray`)

TCP/IP network control plugin for **Harmony-NG** (`v4-time64`) supporting **OPPO Digital** and **Magnetar** Blu-ray players.

## Supported Players & Default Ports

| Brand / Model Series | TCP Port | Player Setup Required |
| :--- | :--- | :--- |
| **OPPO UDP-203 / UDP-205** | `23` | Enable **Network Control** & **Network Standby** |
| **OPPO BDP-103 / BDP-105 / BDP-93 / BDP-95** | `48360` | Enable **Network Control** |
| **OPPO BDP-83 / BDP-83SE** | `19999` | Enable **Network Control** |
| **Magnetar UDP800 / UDP900** | `8102` | Enable **Network Control** & **Network Standby** |

## Configuration

* **Player IP Address (`host`)** — Static IPv4 address of the player (e.g., `192.168.1.50`).
* **TCP Control Port (`port`)** — TCP port for your player series (`23`, `48360`, `19999`, or `8102`).
