# Source baseline

This tree is a derivative of the LoongGPU kernel module.  The commits before the
LG200 work provide the display, memory-management, kernel-API compatibility and
bridge support required by the driver.  The LG200 work adds the compute-pipe
ownership model, DRM compute queues, page-table change tracking, reset and
recovery handling, and the associated display and submission fixes.

The baseline is kept as a separate document so that the functional commits can
describe their invariants and error handling without repeating source-history
details.
