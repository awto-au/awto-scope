# Diamond 3.14 headless build: diamondc build.tcl  (see ../../scripts/run_probe_build.py)
set here   [file normalize [file dirname [info script]]]
set outdir $::env(PROBE_OUT)
file delete -force $outdir/impl $outdir/probe.ldf $outdir/probe.lpf $outdir/probe1.sty
file mkdir $outdir
cd $outdir

prj_project new -name probe -impl impl -dev LCMXO2-1200HC-4TG100C -synthesis lse
prj_src add $here/probe_top.v
# the project's default Logic Preference is probe.lpf; overwrite it with the pin map
file copy -force $here/probe_b3.lpf $outdir/probe.lpf
prj_impl option top probe_top
prj_impl option {include path} $here
prj_project save

prj_run Synthesis -impl impl -forceAll
prj_run Translate -impl impl -forceAll
prj_run Map       -impl impl -forceAll
prj_run PAR       -impl impl -forceAll
prj_run Export    -impl impl -forceAll -task Bitgen
prj_project close

exit
