# Laboratory Equipment Tracker — SQLite edition

## Included initial RFID records
- Student S1: `EA187D05`
- Student S2: `D6BF7C05`
- Equipment E1: `0A1A8F04`
- Equipment E2: `0C1E9504`

The initial names are placeholders because names were not supplied. The E1/E2 records are registered as equipment but are **not marked occupied** until an ISSUE transaction is successfully completed.

## Setup (Windows PowerShell)
1. Extract this ZIP and open the folder in VS Code.
2. Create a virtual environment:
   `py -m venv venv`
3. Activate:
   `.\venv\Scripts\Activate.ps1`
   If blocked, run `Set-ExecutionPolicy -Scope Process -ExecutionPolicy Bypass`, then activate.
4. Install:
   `python -m pip install -r requirements.txt`
5. Copy `.env.example` to `.env` and change the admin password, secret and device token.
6. Run:
   `python app.py`
7. Open `http://127.0.0.1:5000`.

## Website features
- Login-protected dashboard
- ISSUE and RETURN scan session controls
- Manual add/edit/deactivate/reactivate for student and equipment RFID records
- Currently occupied equipment list
- Recent issue/return history
- Historical records retained when a card or item is deactivated

## ESP8266 API
The device must send:
- `Authorization: Bearer <DEVICE_API_TOKEN>`
- `X-Device-ID: <DEVICE_ID>`

Endpoints:
- `GET /api/device/commands`
- `GET /api/device/commands?session_id=<id>`
- `POST /api/device/scan`

The JSON fields expected by the firmware are `session_id`, `scan_type` (`STUDENT` or `EQUIPMENT`), `rfid_uid`, and `device_id`.

## Important notes
- The computer and ESP8266 must be on the same Wi-Fi/LAN.
- Set `SERVER_URL` in the ESP8266 firmware to the computer's current LAN IP, not `127.0.0.1`.
- The two equipment tags are not assumed to be occupied. The occupied list is driven by open database transactions.
- This prototype uses a simple admin password and plain HTTP on a trusted local network. Do not expose it directly to the public internet.
- A return is accepted only when the same student scans the equipment currently issued to them. Add staff confirmation if your lab requires physical receipt verification.
