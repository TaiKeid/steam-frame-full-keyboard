"""Exercise the real worker and UI over an isolated, ephemeral loopback listener."""
import asyncio
import importlib.util
import socket
import ssl
import sys
from pathlib import Path

source = Path(__file__).resolve().parents[1] / "sync/keyboard_sync.py"
spec = importlib.util.spec_from_file_location("keyboard_sync", source)
sync = importlib.util.module_from_spec(spec)
spec.loader.exec_module(sync)


async def run():
    role, config, models = sys.argv[1:]
    r = sync.Replica(Path(config), Path(models), role)
    port = r.config.parent / "port"
    ui = sync.Control(socket.socket(fileno=3))
    service = sync.Service(r, ui)
    if role == "frame":
        ctx, fingerprint = sync.server_context(r.root)

        async def accept(reader, writer):
            await service.serve_one(reader, writer, fingerprint)

        server = await asyncio.start_server(accept, "127.0.0.1", 0, ssl=ctx)
        port.write_text(str(server.sockets[0].getsockname()[1]))
        ui.state("ready")
        async with server:
            await ui.listen()
    else:
        ctx = ssl.SSLContext(ssl.PROTOCOL_TLS_CLIENT)
        ctx.check_hostname = False
        ctx.verify_mode = ssl.CERT_NONE
        reader, writer = await asyncio.open_connection("127.0.0.1", int(port.read_text()), ssl=ctx)
        task = asyncio.create_task(ui.listen())
        direction = await service.client_auth(reader, writer)
        await service.exchange(reader, writer, direction)
        await task


if __name__ == "__main__":
    asyncio.run(run())
