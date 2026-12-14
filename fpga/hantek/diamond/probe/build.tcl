# Diamond 3.14 headless build: diamondc build.tcl  (see ../../scripts/run_probe_build.py)
set here   [file normalize [file dirname [info script]]]
set outdir $::env(PROBE_OUT)
file delete -force $outdir/impl $outdir/probe.ldf $outdir/probe.lpf $outdir/probe1.sty
file mkdir $outdir
cd $outdir

prj_project new -name probe -impl impl -dev LCMXO2-1200HC-4TG100C -synthesis lse
# variant: PROBE_SRC (file), PROBE_TOP (module), PROBE_MODE (localparam MODE in probe_min.v)
set src  [expr {[info exists ::env(PROBE_SRC)]  ? $::env(PROBE_SRC)  : "probe_top.v"}]
set top  [expr {[info exists ::env(PROBE_TOP)]  ? $::env(PROBE_TOP)  : "probe_top"}]
set mode [expr {[info exists ::env(PROBE_MODE)] ? $::env(PROBE_MODE) : ""}]
set fh [open $here/$src r]; set text [read $fh]; close $fh
foreach {var key} {CLKSEL PROBE_CLKSEL CSRST PROBE_CSRST CRINIT PROBE_CRINIT} {
    if {[info exists ::env($key)]} { regsub "localparam $var = \[0-9\]+;" $text "localparam $var = $::env($key);" text }
}
if {$mode ne ""} { regsub {localparam MODE = [0-9]+;} $text "localparam MODE = $mode;" text }
set fh [open $outdir/$src w]; puts -nonewline $fh $text; close $fh
prj_src add $outdir/$src
# the project's default Logic Preference is probe.lpf; overwrite it with the pin map
file copy -force $here/probe_b3.lpf $outdir/probe.lpf
prj_impl option top $top
prj_impl option {include path} $here
prj_project save

prj_run Synthesis -impl impl -forceAll
prj_run Translate -impl impl -forceAll
prj_run Map       -impl impl -forceAll
prj_run PAR       -impl impl -forceAll
prj_run Export    -impl impl -forceAll -task Bitgen
prj_project close

exit
