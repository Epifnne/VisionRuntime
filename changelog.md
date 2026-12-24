# Changelog

## Current changes

### Fixed

- Suspend Hikrobot MVS reads between native timed capture windows so the
  next window can clear the SDK buffer without racing a polling receiver.
- Let stop requests proceed while a window closes, even during an SDK read.
- Finish the previous frame callback before reopening capture. Add regression
  tests for paused reads, concurrent stop requests, and delayed delivery.
