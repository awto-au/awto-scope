// aw2 top for the Hantek 2D82 (LCMXO2-1200HC-4TG100C), Diamond build.
// Core = Amaranth aw2_gateware (byte frontend); SPI = spi_frontend_efb (swappable).
// Pins: aw2_pins.py (LPF). Pin 2 = CH2 offset PWM, high-Z until R_FAST bit 2 is set (awto-2000#27).
`default_nettype none

module aw2_top #(
    parameter BUS_FROM_PLL = 1       // 1: bus/WB clock = PLL 62.5 MHz, 0: pin-1 25 MHz (SPI independent of PLL lock)
) (
    input  wire        clk_in,       // pin 1, 25 MHz
    input  wire        spi_cs_n,     // pin 27
    inout  wire        spi_sck,      // pin 31
    inout  wire        spi_miso,     // pin 32
    inout  wire        spi_mosi,     // pin 49
    input  wire [7:0]  da,
    input  wire [7:0]  db,
    output wire        enca,         // pin 65
    output wire        encb,         // pin 98
    output wire        pwm_ch1,      // pin 3
    output wire        pwm_ch2,      // pin 2, tri-state
    output wire        fast_ch1,     // pin 4
    output wire        fast_ch2,     // pin 99
    output wire        u1_ds, u1_rclk, u1_srclk,
    output wire        u7_ds, u7_rclk, u7_srclk,
    output wire        awg_mute,     // pin 60
    output wire        aux61,        // pin 61, REG1E20 bits 5:4
    inout  wire        dac_pd,       // pin 35: drives 0 while the AWG runs, else Z; read back in STATUS bit 6
    output wire        dac_clk,      // pin 54, same board net as ENCB
    output wire [11:0] dac_d
);
    // ---- PLL: 25 MHz -> VCO 500 -> 250 / 125 / 62.5 MHz ----
    wire clkop, clkos, clkos2, clkintfb, pll_lock;
    wire [7:0] pllc_dato, pll_dati;
    wire [4:0] pllc_adr;
    wire pllc_clk, pllc_rst, pllc_stb, pllc_we, pll_ack;
    EHXPLLJ #(
        .CLKI_DIV(1), .CLKFB_DIV(10),
        .CLKOP_DIV(2), .CLKOS_DIV(4), .CLKOS2_DIV(8), .CLKOS3_DIV(2),
        .CLKOP_ENABLE("ENABLED"), .CLKOS_ENABLE("ENABLED"),
        .CLKOS2_ENABLE("ENABLED"), .CLKOS3_ENABLE("ENABLED"),
        .CLKOP_CPHASE(1), .CLKOS_CPHASE(3), .CLKOS2_CPHASE(7), .CLKOS3_CPHASE(1),
        .CLKOP_FPHASE(0), .CLKOS_FPHASE(0), .CLKOS2_FPHASE(0), .CLKOS3_FPHASE(0),
        .FEEDBK_PATH("INT_DIVD"), .PLL_USE_WB("ENABLED"), .STDBY_ENABLE("DISABLED"),
        .PLLRST_ENA("DISABLED"), .MRST_ENA("DISABLED"), .DPHASE_SOURCE("DISABLED"),
        .PLL_LOCK_MODE(0), .INTFB_WAKE("DISABLED")
    ) pll (
        .CLKI(clk_in), .CLKFB(clkintfb), .PHASESEL1(1'b0), .PHASESEL0(1'b0),
        .PHASEDIR(1'b0), .PHASESTEP(1'b0), .LOADREG(1'b0),
        .STDBY(1'b0), .PLLWAKESYNC(1'b0), .RST(1'b0), .RESETM(1'b0), .RESETC(1'b0),
        .RESETD(1'b0), .ENCLKOP(1'b1), .ENCLKOS(1'b1), .ENCLKOS2(1'b1), .ENCLKOS3(1'b1),
        .PLLCLK(pllc_clk), .PLLRST(pllc_rst), .PLLSTB(pllc_stb), .PLLWE(pllc_we),
        .PLLADDR4(pllc_adr[4]), .PLLADDR3(pllc_adr[3]), .PLLADDR2(pllc_adr[2]),
        .PLLADDR1(pllc_adr[1]), .PLLADDR0(pllc_adr[0]),
        .PLLDATI7(pllc_dato[7]), .PLLDATI6(pllc_dato[6]), .PLLDATI5(pllc_dato[5]), .PLLDATI4(pllc_dato[4]),
        .PLLDATI3(pllc_dato[3]), .PLLDATI2(pllc_dato[2]), .PLLDATI1(pllc_dato[1]), .PLLDATI0(pllc_dato[0]),
        .PLLDATO7(pll_dati[7]), .PLLDATO6(pll_dati[6]), .PLLDATO5(pll_dati[5]), .PLLDATO4(pll_dati[4]),
        .PLLDATO3(pll_dati[3]), .PLLDATO2(pll_dati[2]), .PLLDATO1(pll_dati[1]), .PLLDATO0(pll_dati[0]),
        .PLLACK(pll_ack),
        .CLKOP(clkop), .CLKOS(clkos), .CLKOS2(clkos2), .CLKOS3(),
        .LOCK(pll_lock), .INTLOCK(), .REFCLK(), .CLKINTFB(clkintfb)
    ) /* synthesis FREQUENCY_PIN_CLKI="25.000000" FREQUENCY_PIN_CLKOP="250.000000" FREQUENCY_PIN_CLKOS="125.000000" FREQUENCY_PIN_CLKOS2="62.500000" FREQUENCY_PIN_CLKOS3="250.000000" ICP_CURRENT="7" LPF_RESISTOR="8" */;

    // ENCA/ENCB 125 MHz, 180 deg apart (ODDR); DAC_CLK repeats ENCB (same board net), so ENCB's phase is fixed by the DAC
    // Bench: with this phase the DB sample leads DA by 4 ns (awto-2000#316); the core's A input is DB
    ODDRXE oddr_a (.D0(1'b1), .D1(1'b0), .SCLK(clkos), .RST(1'b0), .Q(enca));
    ODDRXE oddr_b (.D0(1'b0), .D1(1'b1), .SCLK(clkos), .RST(1'b0), .Q(encb));
    ODDRXE oddr_d (.D0(1'b0), .D1(1'b1), .SCLK(clkos), .RST(1'b0), .Q(dac_clk));
    wire [1:0] p61;
    ODDRXE oddr_61 (.D0(p61[0]), .D1(p61[1]), .SCLK(clkos), .RST(1'b0), .Q(aux61));

    // ---- clocks and resets ----
    wire bus_clk = BUS_FROM_PLL ? clkos2 : clk_in;
    // Reset flops power up asserted (GSR); the ADC domain waits for PLL lock.
    wire sync_ok = pll_lock;
    wire bus_ok  = BUS_FROM_PLL ? pll_lock : 1'b1;
    reg [1:0] rst_sync_s = 2'b11, rst_bus_s = 2'b11;
    always @(posedge clkos) rst_sync_s <= {rst_sync_s[0], ~sync_ok};
    always @(posedge bus_clk) rst_bus_s <= {rst_bus_s[0], ~bus_ok};
    wire rst_sync = rst_sync_s[1];
    wire rst_bus  = rst_bus_s[1];

    // ---- SPI front-end <-> core ----
    wire       dac_pd_oe;
    assign dac_pd = dac_pd_oe ? 1'b0 : 1'bz;
    wire       pwm2_v, pwm2_oe;
    assign pwm_ch2 = pwm2_oe ? pwm2_v : 1'bz;
    wire       frame_end, rx_valid, tx_en, tx_pop;
    wire [7:0] rx_data, tx_data;
    spi_frontend_efb #(.WB_CLK_FREQ(BUS_FROM_PLL ? "62.5" : "25")) fe (
        .clk(bus_clk), .rst(rst_bus), .spi_cs_n(spi_cs_n),
        .spi_sck(spi_sck), .spi_miso(spi_miso), .spi_mosi(spi_mosi),
        .frame_end(frame_end), .rx_valid(rx_valid), .rx_data(rx_data),
        .tx_en(tx_en), .tx_data(tx_data), .tx_pop(tx_pop),
        .pll_dati(pll_dati), .pll_ack(pll_ack), .pllc_clk(pllc_clk), .pllc_rst(pllc_rst),
        .pllc_stb(pllc_stb), .pllc_we(pllc_we), .pllc_adr(pllc_adr), .pllc_dato(pllc_dato)
    );

    aw2_gateware core (
        .clk(clkos), .rst(rst_sync), .bus_clk(bus_clk), .bus_rst(rst_bus),
        .adc_a(db), .adc_b(da), .stb(1'b1),   // db is the earlier sample of a pair (bench awto-2000#316)
        .frame_end(frame_end), .rx_valid(rx_valid), .rx_data(rx_data),
        .tx_en(tx_en), .tx_data(tx_data), .tx_pop(tx_pop), .pll_lock(pll_lock),
        .pwm_ch1(pwm_ch1), .pwm_ch2(pwm2_v), .pwm2_oe(pwm2_oe), .fast_ch1(fast_ch1), .fast_ch2(fast_ch2),
        .dac_d(dac_d), .dac_pd_oe(dac_pd_oe), .dac_pd_in(dac_pd), .awg_mute(awg_mute), .p61(p61),
        .u1_ds(u1_ds), .u1_rclk(u1_rclk), .u1_srclk(u1_srclk),
        .u7_ds(u7_ds), .u7_rclk(u7_rclk), .u7_srclk(u7_srclk)
    );

endmodule
`default_nettype wire
