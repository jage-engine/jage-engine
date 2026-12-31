// A job service of the project, bound by the system with BIND_JOB_SERVICE.
package com.silentfuture.testgame;

import android.app.job.JobParameters;
import android.app.job.JobService;

public final class TestJob extends JobService {
    @Override
    public boolean onStartJob(JobParameters params) {
        return false;
    }

    @Override
    public boolean onStopJob(JobParameters params) {
        return false;
    }
}
