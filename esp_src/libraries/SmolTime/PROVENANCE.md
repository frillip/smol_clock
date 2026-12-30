# Where the code comes from

SmolTime is under the MIT licence. It has two parts with different histories.

## The statistics: `src/core/` and `tests/core/`

Written independently for this library in December 2026, by Phil Martin with Claude, from a specification and textbook
mathematics. No NTP implementation's source was consulted, nor RFC 5905's Appendix A, which is a code skeleton. What was
used, and is cited where it is used:

- weighted least squares, and Student's t (Abramowitz and Stegun, *Handbook of Mathematical Functions*, 1964);
- A. Goldenshluger and A. Nemirovski, 1997: intersecting confidence intervals, for how long a line to use;
- T. Gasser, L. Sroka and C. Jennen-Steinmetz, 1986: noise from each point's miss against its neighbours;
- P. J. Huber, *Robust Statistics*, 1981, and L. Kish, *Survey Sampling*, 1965;
- A. Pathak and others, *A Measurement Study of Internet Delay Asymmetry*, PAM 2008.

A full record of what was read, tried and rejected was kept while it was written.

## The client: the rest of `src/` and `tests/`

From [Smol Clock](https://github.com/frillip/smol_clock), at its commit 2fa5615, by Phil Martin with Claude.

That firmware once had NTP statistics derived from chrony (GPL, version 2). They were removed on 2026-12-28 and replaced by
`src/core/`, and none of them is here. The client's authors had worked on that code, though, so the client is not claimed
to be independent work, only not to copy chrony. It was compared with chrony's source on 2026-12-30: with names ignored,
0.3 % of its runs of 30 tokens are also in chrony, all of them lists of plain assignments, against 0.1 % for parts of Smol
Clock that have nothing to do with NTP, and 13 % for the statistics that were removed.
