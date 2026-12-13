#include "timing.h"

#include <xc.h>

#include "../platform/critical.h"

bool timing_init(PpsCaptureSync *sync)
{
    bool aligned = pps_capture_init(sync);

    pps_monitor_init();

    // OC1 before T2/T3, so the first epoch trigger is not missed.
    epoch_output_init();
    epoch_timer_init();
    return aligned;
}


bool timing_snapshot(TimingSnapshot *snapshot)
{
    if (!epoch_timer_measure_due())
    {
        return false;
    }

    // Held off together so the samples describe the same epoch.
    CRITICAL_ENTER();
    epoch_timer_sample(&snapshot->timer);
    pps_capture_sample(&snapshot->capture);
    pps_monitor_sample(&snapshot->monitor);
    epoch_output_sample(&snapshot->output);
    CRITICAL_EXIT();
    return true;
}
