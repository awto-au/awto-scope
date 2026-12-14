// "I am alive" image (awto-2000#257): free-running counter, no PLL, EFB only as pad binding.
// Pin 32 (MISO pad -> MCU PA6): ~6.1 kHz while CS (pin 27) is low, tristate otherwise so SSPI config keeps working.
// Pin 3: ~1.5 Hz blink. Tristate drives T directly (no inverter), see probe_min.v.
`default_nettype none
module probe_hb (
    input  wire        clk_in,      // pin 1, 25 MHz
    input  wire        spi_cs_n,    // pin 27
    inout  wire        spi_sck,     // pin 31
    inout  wire        spi_miso,    // pin 32
    inout  wire        spi_mosi,    // pin 49
    input  wire [7:0]  da,
    input  wire [7:0]  db,
    output wire        enca,
    output wire        encb,
    output wire        pwm_ch1,     // pin 3
    input  wire        pin2_in,
    output wire        fast_ch1,
    output wire        fast_ch2,
    output wire        afe1_ds, afe1_shcp, afe1_stcp,
    output wire        afe2_ds, afe2_shcp, afe2_stcp,
    output wire        awg_mute,
    output wire        dac_pd,
    output wire        dac_clk,
    output wire [11:0] dac_d
);
    assign enca = 1'b0;
    assign encb = 1'b0;
    assign fast_ch1 = 1'b0;
    assign fast_ch2 = 1'b0;
    assign afe1_ds = 1'b0;
    assign afe1_shcp = 1'b0;
    assign afe1_stcp = 1'b0;
    assign afe2_ds = 1'b0;
    assign afe2_shcp = 1'b0;
    assign afe2_stcp = 1'b0;
    assign awg_mute = 1'b0;
    assign dac_pd = 1'b1;
    assign dac_clk = 1'b0;
    assign dac_d = 12'h800;

    reg [23:0] cnt = 24'd0;
    always @(posedge clk_in) cnt <= cnt + 24'd1;

    reg hb_fast = 1'b0, hb_slow = 1'b0;
    always @(posedge clk_in) begin
        hb_fast <= cnt[11];
        hb_slow <= cnt[23];
    end
    wire efb_ack;  // WBACKO stays 0 (bus idle); ORed in so synthesis keeps the EFB that binds the SPI pads
    assign pwm_ch1 = hb_slow | efb_ack;

    // EFB SPI is instantiated only to bind pads 31/32/49 (Diamond refuses LOCATE there); its WISHBONE bus is idle
    wire sck_i, miso_i, mosi_i;
    BB bb_sck  (.I(1'b0), .T(1'b1), .O(sck_i),  .B(spi_sck));
    BB bb_mosi (.I(1'b0), .T(1'b1), .O(mosi_i), .B(spi_mosi));
    // T high = tristate: released while CS is high
    BB bb_miso (.I(hb_fast), .T(spi_cs_n), .O(miso_i), .B(spi_miso));

    EFB #(
        .EFB_I2C1("DISABLED"), .EFB_I2C2("DISABLED"), .EFB_SPI("ENABLED"),
        .EFB_TC("DISABLED"), .EFB_UFM("DISABLED"),
        .EFB_WB_CLK_FREQ("25"), .DEV_DENSITY("1200L"),
        .SPI_MODE("SLAVE"), .SPI_LSB_FIRST("DISABLED"), .SPI_CLK_INV("DISABLED"),
        .SPI_PHASE_ADJ("DISABLED"), .SPI_SLAVE_HANDSHAKE("DISABLED"), .SPI_CLK_DIVIDER(1)
    ) efb (
        .WBCLKI(clk_in), .WBRSTI(1'b0), .WBCYCI(1'b0), .WBSTBI(1'b0), .WBWEI(1'b0),
        .WBACKO(efb_ack),
        .WBADRI7(1'b0), .WBADRI6(1'b0), .WBADRI5(1'b0), .WBADRI4(1'b0),
        .WBADRI3(1'b0), .WBADRI2(1'b0), .WBADRI1(1'b0), .WBADRI0(1'b0),
        .WBDATI7(1'b0), .WBDATI6(1'b0), .WBDATI5(1'b0), .WBDATI4(1'b0),
        .WBDATI3(1'b0), .WBDATI2(1'b0), .WBDATI1(1'b0), .WBDATI0(1'b0),
        .PLL0DATI7(1'b0), .PLL0DATI6(1'b0), .PLL0DATI5(1'b0), .PLL0DATI4(1'b0),
        .PLL0DATI3(1'b0), .PLL0DATI2(1'b0), .PLL0DATI1(1'b0), .PLL0DATI0(1'b0), .PLL0ACKI(1'b0),
        .PLL1DATI7(1'b0), .PLL1DATI6(1'b0), .PLL1DATI5(1'b0), .PLL1DATI4(1'b0),
        .PLL1DATI3(1'b0), .PLL1DATI2(1'b0), .PLL1DATI1(1'b0), .PLL1DATI0(1'b0), .PLL1ACKI(1'b0),
        .SPISCKI(sck_i), .SPIMISOI(miso_i), .SPIMOSII(mosi_i), .SPISCSN(spi_cs_n),
        .TCCLKI(1'b0), .TCRSTN(1'b1), .TCIC(1'b0), .UFMSN(1'b1)
    );
endmodule
`default_nettype wire
