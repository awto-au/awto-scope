# Diamond 3.14 headless Test & Diag build: diamondc build.tcl  (driver: scripts/run_testdiag_diamond_build.py)
# Env: TD_OUT (work dir; holds td_gateware.v + aw2_pins.lpf from the driver), TD_BUS_FROM_PLL (0/1)
set here   [file normalize [file dirname [info script]]]
set outdir $::env(TD_OUT)
file delete -force $outdir/impl $outdir/testdiag.ldf $outdir/testdiag.sty
cd $outdir

prj_project new -name testdiag -impl impl -dev LCMXO2-1200HC-4TG100C -synthesis lse
set fh [open $here/testdiag_top.v r]; set text [read $fh]; close $fh
if {[info exists ::env(TD_BUS_FROM_PLL)]} {
    regsub {parameter BUS_FROM_PLL = [01]} $text "parameter BUS_FROM_PLL = $::env(TD_BUS_FROM_PLL)" text
}
set fh [open $outdir/testdiag_top.v w]; puts -nonewline $fh $text; close $fh
prj_src add $outdir/testdiag_top.v
prj_src add $here/../aw2/spi_frontend_efb.v
prj_src add $outdir/td_gateware.v
file copy -force $outdir/aw2_pins.lpf $outdir/testdiag.lpf   ;# default Logic Preference file
prj_impl option top testdiag_top
# PAR: timing-driven placement; cost table (seed) overridable via TD_PAR_COST
prj_strgy set_value -strategy Strategy1 PROP_PAR_parPathBased=On
if {[info exists ::env(TD_PAR_COST)]} {
    prj_strgy set_value -strategy Strategy1 PROP_PAR_PlcStCostTblParDes=$::env(TD_PAR_COST)
}
prj_project save

prj_run Synthesis -impl impl -forceAll
prj_run Translate -impl impl -forceAll
prj_run Map       -impl impl -forceAll
prj_run PAR       -impl impl -forceAll
prj_run Export    -impl impl -forceAll -task Bitgen
prj_project close

exit
