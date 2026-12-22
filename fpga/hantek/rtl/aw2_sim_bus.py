"""Byte-port driver shared by the byte-frontend sims of aw2_gateware."""


class ByteBus:
    def __init__(self, dut, check_tx_en=False):
        self.dut = dut
        self.check_tx_en = check_tx_en

    async def tick(self, ctx, n=1):
        for _ in range(n): await ctx.tick("bus")

    async def send(self, ctx, b):
        dut = self.dut
        ctx.set(dut.rx_data, b); ctx.set(dut.rx_valid, 1)
        await self.tick(ctx); ctx.set(dut.rx_valid, 0); await self.tick(ctx, 2)

    async def frame(self, ctx, cmd, addr, data=(), reads=0):
        dut, bus_tick = self.dut, self.tick
        for b in (cmd, addr >> 8, addr & 0xFF, *data): await self.send(ctx, b)
        got = []
        for _ in range(reads):
            await bus_tick(ctx, 3)                       # tx_data settles in 2
            if self.check_tx_en:
                assert ctx.get(dut.tx_en), "tx_en low in read phase"
            got.append(ctx.get(dut.tx_data))
            ctx.set(dut.tx_pop, 1); await bus_tick(ctx); ctx.set(dut.tx_pop, 0)
        ctx.set(dut.frame_end, 1); await bus_tick(ctx); ctx.set(dut.frame_end, 0)
        await bus_tick(ctx, 2)
        return got
