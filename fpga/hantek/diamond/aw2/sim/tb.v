`timescale 1ns/1ps
// Integrated sim: aw2_top + emitted aw2_gateware + behavioural primitive stand-ins (models.v).
// The EFB model is a crude byte-level stand-in, not Lattice's: real SPI timing is untested.
module tb;
  reg clk_in = 0; always #20 clk_in = ~clk_in;
  reg cs_n = 1;
  wire pwm1, enca, encb, f1, f2, a1d, a1s, a1t, a2d, a2s, a2t, mute, dclk;
  tri1 pd;   // board pull-up on the DAC_PD net
  wire [11:0] dd;
  aw2_top #(.BUS_FROM_PLL(1)) dut (.clk_in(clk_in), .spi_cs_n(cs_n), .da(8'h5A), .db(8'hA5),
    .enca(enca), .encb(encb), .spi_sck(), .spi_miso(), .spi_mosi(), .pwm_ch2(), .pwm_ch1(pwm1),
    .fast_ch1(f1), .fast_ch2(f2), .u1_ds(a1d), .u1_rclk(a1s), .u1_srclk(a1t),
    .u7_ds(a2d), .u7_rclk(a2s), .u7_srclk(a2t), .awg_mute(mute), .aux61(), .dac_pd(pd), .dac_clk(dclk), .dac_d(dd));
  reg [7:0] m;
  integer i, n, p, seq, bad = 0;
  reg [11:0] prev;
  reg [7:0] rd [0:15];
  task b(input [7:0] x); begin dut.fe.efb.xfer(x, m); end endtask
  task chk(input [7:0] got, input [7:0] exp, input [255:0] what);
    begin if (got !== exp) begin bad = bad + 1; $display("FAIL %0s got %h exp %h", what, got, exp); end end
  endtask
  task readn(input [15:0] a, input integer cnt);
    begin
      cs_n = 0; b(8'h03); b(a[15:8]); b(a[7:0]);
      n = 0; m = 8'hFF;
      while (m !== 8'h00 && n < 6) begin b(8'hFF); n = n + 1; end
      for (i = 0; i < cnt; i = i + 1) begin b(8'hFF); rd[i] = m; end
      cs_n = 1; repeat (60) @(posedge dut.bus_clk);
    end
  endtask
  task writen(input [15:0] a, input [7:0] d0, input [7:0] d1);
    begin cs_n = 0; b(8'h02); b(a[15:8]); b(a[7:0]); b(d0); b(d1); cs_n = 1; repeat (60) @(posedge dut.bus_clk); end
  endtask
  initial begin
    wait (!dut.rst_bus); repeat (200) @(posedge dut.bus_clk);
    chk(dut.fe.efb.cr1, 8'h80, "cr1 SPE"); chk(dut.fe.efb.cr2, 8'h20, "cr2 SDBRE");
    readn(16'h1F08, 2);  chk(rd[0], 8'h09, "version"); chk(rd[1], 8'h01, "pll lock");
    readn(16'h1F10, 4);
    chk(rd[0], "A", "id0"); chk(rd[1], "W", "id1"); chk(rd[2], "2", "id2"); chk(rd[3], "G", "id3");
    writen(16'h1D10, 8'h00, 8'h40); readn(16'h1D10, 2);
    chk(rd[0], 8'hA5, "cfg write-only 1"); chk(rd[1], 8'hA5, "cfg write-only 2");   // config reads come from the MCU copy
    writen(16'h1D12, 8'hCD, 8'hAB);
    writen(16'h1D20, 8'h01, 8'h00); chk({7'b0, f1}, 8'h01, "fast_ch1"); chk({7'b0, f2}, 8'h00, "fast_ch2");
    chk({7'b0, pd}, 8'h01, "dac_pd idle Z");
    readn(16'h1C00, 1); chk({7'b0, rd[0][6]}, 8'h01, "status bit6 idle"); chk({7'b0, mute}, 8'h00, "mute");
    readn(16'h0000, 2);   // ring read path alive (value not checked)
    // AWG table playback through the pmi_ram_dp model: table[i] = i (low byte, then bits [11:8]) written in 4 page frames,
    // word 0x00800000 = one index per clock; every output must equal the previous + 1 mod 512 (rtl/aw2_gateware.py --byte-sim)
    for (p = 0; p < 4; p = p + 1) begin
      cs_n = 0; b(8'h02); b(8'h20 + p); b(8'h00);
      for (i = 0; i < 128; i = i + 1) begin b((p * 128 + i) & 8'hFF); b((p * 128 + i) >> 8); end
      cs_n = 1; repeat (60) @(posedge dut.bus_clk);
    end
    writen(16'h1E26, 8'h80, 8'h00); writen(16'h1E20, 8'h01, 8'h00);
    repeat (300) @(posedge dut.clkos); prev = dd; seq = 0;
    repeat (1200) begin @(posedge dut.clkos); if (dd !== ((prev + 1) & 12'h1FF)) seq = seq + 1; prev = dd; end
    chk({7'b0, pd}, 8'h00, "dac_pd driven low while running");
    readn(16'h1C00, 1); chk({7'b0, rd[0][6]}, 8'h00, "status bit6 running");
    if (seq != 0) begin bad = bad + 1; $display("FAIL awg table playback: %0d breaks", seq); end
    if (bad == 0) $display("PASS"); else $display("FAILED %0d", bad);
    $finish;
  end
  initial begin #3000000; $display("TIMEOUT"); $finish; end
endmodule
