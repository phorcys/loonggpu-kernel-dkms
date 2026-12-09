# DDC polling deadlines

The LG200 DDC adapter budgets 500 ms for one complete I2C transfer and at most
10 ms for each command handshake. Both are jiffies deadlines, so their ordering
must use wrap-aware time comparisons. A numeric minimum of absolute deadlines
can select the later deadline when the counter wraps, extending a handshake
past its intended limit or cutting it short.

Polling checks the deadline before reading completion status. The former
do/while loop sampled once even after the transfer had expired; a ready status
then returned success and allowed subsequent bytes to keep bypassing the total
budget. An exhausted budget now returns `-ETIMEDOUT` without another status
sample. Error cleanup still requests STOP, but does not start a fresh wait
budget or claim that STOP completed without observing it in time.

These are polling budgets, not hard wall-clock deadlines: scheduler delays and
MMIO execution can extend elapsed time. The change neither resets the bus nor
proves recovery from a physically stuck sink. It does not alter register command
encoding, normal repeated START, the last read-byte NACK, or successful EDID
contents.

`tests/verify-dc-contracts.py` extracts the production timeout, wait and STOP
functions into `dc-i2c-poll.c`. The strict/UBSan fixture checks five counter
origins, including unsigned wrap, against six remaining budgets. It covers
stalled status, ready status before expiry, expiry and one tick after expiry,
and verifies that STOP is requested even when no wait budget remains. Existing
cases retain stale-status, NACK and STOP-busy checks. This host model establishes
software control flow; real EDID reads and display recovery are separate hardware
regressions recorded in `WORKLOG.md` in the enclosing workspace.
