"""Dump the HALMET GATT tree + probe OTA service lookups."""
import asyncio
from bleak import BleakClient, BleakScanner

API_SERVICE = "f1b7c6d0-4e77-4d32-9a5d-6de7a1b4c801"
OTA_SERVICE = "f1b7c6d2-4e77-4d32-9a5d-6de7a1b4c801"
OTA_CTRL = "f1b7c6d3-4e77-4d32-9a5d-6de7a1b4c801"


async def main():
    ds = await BleakScanner.discover(timeout=12, return_adv=True)
    dev = None
    for d, ad in ds.values():
        n = (ad.local_name or d.name or "") or ""
        # key on the API service UUID (stable) or name prefixes
        if API_SERVICE in [str(u).lower() for u in ad.service_uuids] \
                or n.startswith("HALMET") or n.startswith("NAVLink"):
            dev = d
            print("candidate: %s name=%r uuids=%s" % (d.address, n, ad.service_uuids))
            break
    if not dev:
        print("device not found")
        return
    print("connecting to %s (%s)" % (dev.address, dev.name))
    async with BleakClient(dev) as c:
        for s in c.services:
            print("SERVICE %s" % s.uuid)
            for ch in s.characteristics:
                print("    CHAR %s props=%s" % (ch.uuid, ch.properties))
        for label, uuid in (("API", API_SERVICE), ("OTA", OTA_SERVICE)):
            svc = c.services.get_service(uuid)
            print("get_service(%s lower) -> %s" % (label, svc))
            if svc is None:
                svc = c.services.get_service(uuid.upper())
                print("get_service(%s UPPER) -> %s" % (label, svc))
        # try a characteristic-level lookup too (searches all services)
        ch = c.services.get_characteristic(OTA_CTRL)
        print("get_characteristic(OTA_CTRL) -> %s" % ch)


asyncio.run(main())