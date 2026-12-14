// SPI front-end: MachXO2 EFB hardened user-SPI slave -> aw2 byte-stream port.
// EFB wiring and SPI engine follow the benched probe6 (awto-2000#257): WBCLKI = PLL CLKOS2 with
// PLL_USE_WB (EFB PLL ports pass through to the top), SPI*EN straight to the pad T pins, reset
// must not depend on PLL lock. Byte-contract bridge on top of that engine is simulation-only.
//
// Byte contract (bus clock domain, one clock = clk):
//   frame_end    pulse after CS high and RX flushed (core returns to CMD phase); keep CS high >= 2 us
//   rx_valid     pulse, rx_data = byte received from MOSI
//   tx_en        level: core wants bytes; when TRDY, load tx_data into TXDR and pulse tx_pop
//   tx_data      next byte; settled 2 clocks after rx_valid/tx_pop (each WB cycle is >= 3 clocks)
// Wire framing with SDBRE: read = [cmd][ah][al] then FF clocks until MISO = 00 marker, then data.
`default_nettype none

module spi_frontend_efb #(
    parameter WB_CLK_FREQ = "62.5",
    parameter CR_INIT = 1             // 1: write CR2 (SDBRE) / CR1 (SPE) as benched probe6; 0: rely on the config preload
) (
    input  wire       clk,
    input  wire       rst,
    input  wire       spi_cs_n,   // pin 27
    inout  wire       spi_sck,    // pin 31, shared with sysCONFIG SSPI
    inout  wire       spi_miso,   // pin 32
    inout  wire       spi_mosi,   // pin 49
    output reg        frame_end,
    output reg        rx_valid,
    output reg  [7:0] rx_data,
    input  wire       tx_en,
    input  wire [7:0] tx_data,
    output reg        tx_pop,
    // EFB <-> EHXPLLJ WISHBONE pass-through (PLL_USE_WB)
    input  wire [7:0] pll_dati,
    input  wire       pll_ack,
    output wire       pllc_clk, pllc_rst, pllc_stb, pllc_we,
    output wire [4:0] pllc_adr,
    output wire [7:0] pllc_dato
);
    // ---- WISHBONE master engine ----
    reg        wb_cyc, wb_we;
    reg  [7:0] wb_adr, wb_dato, wb_rdat;
    wire [7:0] wb_dati;
    wire       wb_ack;
    reg  [1:0] bs;
    reg        go, go_we;
    reg  [7:0] go_adr, go_dat;
    wire       done = (bs == 2'd2);

    always @(posedge clk) begin
        if (rst) begin
            bs <= 2'd0; wb_cyc <= 1'b0; wb_we <= 1'b0;
        end else case (bs)
            2'd0: if (go) begin
                      wb_cyc <= 1'b1; wb_we <= go_we; wb_adr <= go_adr; wb_dato <= go_dat;
                      bs <= 2'd1;
                  end
            2'd1: if (wb_ack) begin
                      wb_cyc <= 1'b0; wb_we <= 1'b0; wb_rdat <= wb_dati; bs <= 2'd2;
                  end
            default: bs <= 2'd0;
        endcase
    end

    // SPI core registers (TN-02163 table 9.1); SPISR: TRDY = bit 4, RRDY = bit 3
    localparam [7:0] A_CR1 = 8'h55, A_CR2 = 8'h56, A_TXDR = 8'h59, A_SR = 8'h5A, A_RXDR = 8'h5B;
    localparam [7:0] CR2_INIT = 8'h20;  // slave, SDBRE, mode 0, MSB first
    localparam [7:0] CR1_INIT = 8'h80;  // SPE

    reg [2:0] cs_s;
    always @(posedge clk) cs_s <= {cs_s[1:0], spi_cs_n};
    wire cs_idle = cs_s[1];
    wire cs_fall = cs_s[2] & ~cs_s[1];

    localparam [2:0] S_INIT = 3'd0, S_RDSR = 3'd1, S_DEC = 3'd2, S_WAIT = 3'd3,
                     S_RXP  = 3'd4, S_TXD  = 3'd5, S_REARM = 3'd6;
    reg [2:0] st;
    reg [1:0] init_i;
    reg       dirty;
    reg [1:0] idle_polls;

    always @(posedge clk) begin
        go <= 1'b0; frame_end <= 1'b0; rx_valid <= 1'b0; tx_pop <= 1'b0;
        if (rst) begin
            st <= S_INIT; init_i <= 2'd0; dirty <= 1'b0; idle_polls <= 2'd0;
        end else begin
            case (st)
            S_INIT: if (!CR_INIT) st <= S_RDSR;
                    else if (bs == 2'd0 && !go) begin
                go <= 1'b1; go_we <= 1'b1;
                if (init_i == 2'd0) begin go_adr <= A_CR2; go_dat <= CR2_INIT; end
                else                begin go_adr <= A_CR1; go_dat <= CR1_INIT; end
                init_i <= init_i + 2'd1;
                st <= S_WAIT;
            end
            S_WAIT: if (done) st <= (init_i == 2'd1) ? S_INIT : S_RDSR;
            S_RDSR: if (bs == 2'd0 && !go) begin
                if (cs_idle && dirty && idle_polls == 2'd2) begin
                    // core reset flushes stale TX/RX between frames
                    go <= 1'b1; go_we <= 1'b1; go_adr <= A_CR2; go_dat <= CR2_INIT;
                    dirty <= 1'b0; idle_polls <= 2'd0; st <= S_REARM; frame_end <= 1'b1;
                end else begin
                    go <= 1'b1; go_we <= 1'b0; go_adr <= A_SR; go_dat <= 8'h00; st <= S_DEC;
                end
            end
            S_REARM: if (done) st <= S_RDSR;
            S_DEC: if (done) begin
                st <= S_RDSR;
                if (tx_en && !cs_idle && wb_rdat[4]) begin
                    go <= 1'b1; go_we <= 1'b1; go_adr <= A_TXDR; go_dat <= tx_data;
                    tx_pop <= 1'b1; st <= S_TXD; idle_polls <= 2'd0;
                end else if (wb_rdat[3]) begin
                    go <= 1'b1; go_we <= 1'b0; go_adr <= A_RXDR; go_dat <= 8'h00; st <= S_RXP; idle_polls <= 2'd0;
                end else if (cs_idle) begin
                    if (idle_polls != 2'd2) idle_polls <= idle_polls + 2'd1;
                end else
                    idle_polls <= 2'd0;
            end
            S_TXD: if (done) st <= S_RDSR;
            S_RXP: if (done) begin
                dirty <= 1'b1; st <= S_RDSR;
                rx_valid <= 1'b1; rx_data <= wb_rdat;
            end
            default: st <= S_INIT;
            endcase
            if (cs_fall) idle_polls <= 2'd0;
        end
    end

    // ---- user SPI pads: EFB ports reach the shared SPI pins through pad buffers ----
    wire sck_i, sck_o, sck_en, miso_i, miso_o, miso_en, mosi_i, mosi_o, mosi_en;
    // SPI*EN drives T directly; an inverter here sets TSMUX=INV in the pad tile (V07 has none)
    BB bb_sck  (.I(sck_o),  .T(sck_en),  .O(sck_i),  .B(spi_sck));
    BB bb_miso (.I(miso_o), .T(miso_en), .O(miso_i), .B(spi_miso));
    BB bb_mosi (.I(mosi_o), .T(mosi_en), .O(mosi_i), .B(spi_mosi));

    EFB #(
        .EFB_I2C1("DISABLED"), .EFB_I2C2("DISABLED"), .EFB_SPI("ENABLED"),
        .EFB_TC("DISABLED"), .EFB_UFM("DISABLED"),
        .EFB_WB_CLK_FREQ(WB_CLK_FREQ), .DEV_DENSITY("1200L"),
        .SPI_MODE("SLAVE"), .SPI_LSB_FIRST("DISABLED"), .SPI_CLK_INV("DISABLED"),
        .SPI_PHASE_ADJ("DISABLED"), .SPI_SLAVE_HANDSHAKE("DISABLED"), .SPI_CLK_DIVIDER(1)
    ) efb (
        .WBCLKI(clk), .WBRSTI(1'b0), .WBCYCI(wb_cyc), .WBSTBI(wb_cyc), .WBWEI(wb_we),
        .WBADRI7(wb_adr[7]), .WBADRI6(wb_adr[6]), .WBADRI5(wb_adr[5]), .WBADRI4(wb_adr[4]),
        .WBADRI3(wb_adr[3]), .WBADRI2(wb_adr[2]), .WBADRI1(wb_adr[1]), .WBADRI0(wb_adr[0]),
        .WBDATI7(wb_dato[7]), .WBDATI6(wb_dato[6]), .WBDATI5(wb_dato[5]), .WBDATI4(wb_dato[4]),
        .WBDATI3(wb_dato[3]), .WBDATI2(wb_dato[2]), .WBDATI1(wb_dato[1]), .WBDATI0(wb_dato[0]),
        .WBDATO7(wb_dati[7]), .WBDATO6(wb_dati[6]), .WBDATO5(wb_dati[5]), .WBDATO4(wb_dati[4]),
        .WBDATO3(wb_dati[3]), .WBDATO2(wb_dati[2]), .WBDATO1(wb_dati[1]), .WBDATO0(wb_dati[0]),
        .WBACKO(wb_ack),
        .PLL0DATI7(pll_dati[7]), .PLL0DATI6(pll_dati[6]), .PLL0DATI5(pll_dati[5]), .PLL0DATI4(pll_dati[4]),
        .PLL0DATI3(pll_dati[3]), .PLL0DATI2(pll_dati[2]), .PLL0DATI1(pll_dati[1]), .PLL0DATI0(pll_dati[0]), .PLL0ACKI(pll_ack),
        .PLLCLKO(pllc_clk), .PLLRSTO(pllc_rst), .PLL0STBO(pllc_stb), .PLLWEO(pllc_we),
        .PLLADRO4(pllc_adr[4]), .PLLADRO3(pllc_adr[3]), .PLLADRO2(pllc_adr[2]), .PLLADRO1(pllc_adr[1]), .PLLADRO0(pllc_adr[0]),
        .PLLDATO7(pllc_dato[7]), .PLLDATO6(pllc_dato[6]), .PLLDATO5(pllc_dato[5]), .PLLDATO4(pllc_dato[4]),
        .PLLDATO3(pllc_dato[3]), .PLLDATO2(pllc_dato[2]), .PLLDATO1(pllc_dato[1]), .PLLDATO0(pllc_dato[0]),
        .PLL1DATI7(1'b0), .PLL1DATI6(1'b0), .PLL1DATI5(1'b0), .PLL1DATI4(1'b0),
        .PLL1DATI3(1'b0), .PLL1DATI2(1'b0), .PLL1DATI1(1'b0), .PLL1DATI0(1'b0), .PLL1ACKI(1'b0),
        .SPISCKI(sck_i), .SPIMISOI(miso_i), .SPIMOSII(mosi_i), .SPISCSN(spi_cs_n),
        .SPISCKO(sck_o), .SPISCKEN(sck_en), .SPIMISOO(miso_o), .SPIMISOEN(miso_en),
        .SPIMOSIO(mosi_o), .SPIMOSIEN(mosi_en),
        .TCCLKI(1'b0), .TCRSTN(1'b1), .TCIC(1'b0), .UFMSN(1'b1)
    );
endmodule
`default_nettype wire
