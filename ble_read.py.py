import asyncio
import json
import requests
from bleak import BleakClient, BleakScanner

SERVICE_UUID = "4fafc201-1fb5-459e-8fcc-c5c9c331914b"
TX_CHAR_UUID = "beb5483e-36e1-4688-b7f5-ea07361b26a8"
STATUS_UUID = "1c95d5e3-d8f7-413a-bf3d-7a2e5d7be87e"

LOCATION_URL = "http://192.168.0.150/api/addHistory"
DIAGNOSTICS_URL = "http://192.168.0.150/api/addDiagnostics"

PAGE_IDLE_TIMEOUT = 6.0
HTTP_TIMEOUT = 10.0


async def post_json(url: str, payload: dict) -> int:
    def _send():
        resp = requests.post(url, json=payload, timeout=HTTP_TIMEOUT)
        return resp.status_code

    return await asyncio.to_thread(_send)


async def drain_session(client: BleakClient) -> None:
    queue: asyncio.Queue[str] = asyncio.Queue()
    loop = asyncio.get_running_loop()

    def handle_notification(_sender, data: bytearray) -> None:
        text = data.decode("utf-8", errors="replace")
        loop.call_soon_threadsafe(queue.put_nowait, text)

    await client.start_notify(TX_CHAR_UUID, handle_notification)
    try:
        while True:
            try:
                raw_payload = await asyncio.wait_for(queue.get(), timeout=PAGE_IDLE_TIMEOUT)
            except asyncio.TimeoutError:
                print("No more BLE pages in this wake cycle.")
                break

            try:
                parsed = json.loads(raw_payload)
            except json.JSONDecodeError as exc:
                print(f"Invalid JSON page: {exc}")
                await client.write_gatt_char(STATUS_UUID, b"\x00", response=True)
                break

            print(f"Page received from ESP32: {parsed}")

            if "readings" in parsed:
                url = LOCATION_URL
            elif "diagnostics" in parsed:
                url = DIAGNOSTICS_URL
            else:
                print("Payload missing 'readings' or 'diagnostics' key.")
                await client.write_gatt_char(STATUS_UUID, b"\x00", response=True)
                break

            try:
                status_code = await post_json(url, parsed)
                print(f"POST {url} -> {status_code}")
                ok = status_code in (200, 201)
            except Exception as exc:
                print(f"HTTP POST failed: {exc}")
                ok = False

            status_byte = b"\x01" if ok else b"\x00"
            await client.write_gatt_char(STATUS_UUID, status_byte, response=True)
            print(f"Replied status {status_byte[0]} to ESP32.")

            if not ok:
                break
    finally:
        try:
            await client.stop_notify(TX_CHAR_UUID)
        except Exception:
            pass


async def receive_from_esp32() -> None:
    print("Waiting for ESP32 transmission...")
    while True:
        device = await BleakScanner.find_device_by_filter(
            lambda d, ad: SERVICE_UUID.lower() in [u.lower() for u in (ad.service_uuids or [])],
            timeout=10.0,
        )
        if not device:
            continue

        try:
            async with BleakClient(device, timeout=12.0) as client:
                print(f"Connected to {device.address} (MTU={client.mtu_size})")
                await drain_session(client)
        except Exception as exc:
            print(f"Transfer cycle skipped/error: {exc}")

        await asyncio.sleep(2.0)


if __name__ == "__main__":
    asyncio.run(receive_from_esp32())