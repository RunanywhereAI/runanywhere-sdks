#ifndef RAC_INFRASTRUCTURE_DOWNLOAD_DOWNLOAD_SHUTDOWN_INTERNAL_H
#define RAC_INFRASTRUCTURE_DOWNLOAD_DOWNLOAD_SHUTDOWN_INTERNAL_H

// Internal (not installed): the download orchestrator's part of the SDK
// lifecycle, called by rac_shutdown() and rac_init().

namespace rac::download {

// Cancel every running download task, keep its partial bytes on disk so the
// next start resumes from them, wait a short time for the workers to stop, and
// refuse new downloads until allow_downloads() is called.
void cancel_downloads_for_shutdown();

// Accept new downloads again (the next rac_init()).
void allow_downloads();

}  // namespace rac::download

#endif  // RAC_INFRASTRUCTURE_DOWNLOAD_DOWNLOAD_SHUTDOWN_INTERNAL_H
