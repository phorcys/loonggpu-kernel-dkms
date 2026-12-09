# LG200 scanout startup recovery

V2 programs timing while scanout is disabled, then enables the CRTC and its
transport in `crtc_enable`. The vendor `dc_crtc_timing_set` instead writes
`CRTC_CFG_ENABLE` together with timing configuration and checks bit 24 afterwards.
Keeping that check in V2's `mode_set` sampled a stopped pipe and missed faults
that appear when scanning starts. Its reset helper also warned on exhausted
retries but did not report failure.

The check now runs after CRTC and transport enable, using the existing vendor
reset-settle interval of 30 ms. A set bit invokes the existing 10 ms / 30 ms
reset handshake, with at most eight attempts. Failure shuts down scanout,
panel output and the transport, then returns `-EIO` to the existing atomic
link-status/error path. The hardware address banks and format are not replaced
by recovery. No delay or recovery is added to ordinary flips or disable.

This adds 30 ms to each CRTC enable; recovery adds at most 320 ms of requested
sleep, excluding scheduling overhead. It is a bounded startup sample, not a
runtime fault monitor or a proof covering every possible refresh interval.
The source retains the DP sink admission change; HDMI is excluded from that
validation branch.

## Evidence and limits

[KERNEL] Vendor `loonggpu_dc_crtc.c` sets ENABLE at line 288 and checks bit 24
after the active configuration write at lines 365–375. Bit 24 is called buffer
overflow by vendor code but is not defined by manual chapter 27. Its exact
meaning and relation to visible corruption remain `UNRESOLVED`.

[HW] During n157 IGT `basic-plain-flip` exit on module 4BB2C69…, HDMI bit 24
changed from zero to one. The user reported repeated text falling down HDMI;
the internal panel stayed normal. A static console redraw with ordinary
console logging suppressed did not remove the fault (I5). Normal reload of
122B154… restored the display (I6), and one identical three-test sequence on
that version passed both software checks and visual feedback (I7). This does
not distinguish an intermittent startup fault from a source-specific regression.
Earlier visually normal cases also had bit 24 set. Successful reload alone is
not proof of a fix.

[HOST] The production enable/reset functions are extracted into
`tests/dc-hdmi-enable.c`. Scripted I/O exposes the fault only after scanout and
transport are enabled, checks successful recovery after one through eight
rounds, and checks persistent fault shutdown/error return. It also verifies
format/status preservation, GPIO guard restoration and no delay on disable
for HDMI and eDP. Negative variants omit startup checking or swallow the reset
error. These models do not prove the hardware meaning of bit 24.

Hardware validation of the revised startup check is tracked in root WORKLOG.md
and `tmp/nvk-n158-hdmi-recovery`; software PASS alone cannot close I4.

[HW] Candidate 20C99D573FF2809F2E361A6 passed the same three cases, plus
`2x-plain-flip` and `plain-flip-ts-check`: five subtests, nine dynamic output
combinations, no new kernel errors or endpoint bit24. I8/I9 and final I10 confirmed both
consoles normal, without falling text or residue. The dual case uses the common 1280x1024 mode; single cases use
native modes. No startup recovery was triggered, so real-hardware reset-path
and persistent-fault shutdown remain unverified. Neither this nor the older
version control reproduces I4 reliably; its recurrence risk is still open.
