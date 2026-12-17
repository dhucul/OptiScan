# Disc Balance algorithm audit

**OptiScan · Menu 26 · Full scan · Scoring method v8 · 17 December 2026**

## What the score can tell you

**Failures across multiple passes now accumulate.** With identical timing, 50 failures on one pass score 18. The same failure pattern on all six passes scores 3. Additional confirmation reads around suspect addresses cannot dilute the failure fraction. Successful audio from an earlier visit can expose a disagreement even if the drive had to retry and no prepared reference was available.

**Replaying the three saved scans** produced the same numbers as version 7. The stored records show no failed sample commands. They include two cache failures across the scans and one conflicting audio address. The raw audio payloads were never saved, so a replay cannot check for additional cross-speed disagreements that the previous version might have missed.

| Saved scan (UTC) | Recorded | After speed loss | After cache failure | After audio mismatch | Final grade |
|---|---:|---:|---:|---:|---|
| 20:08:14 | 96 | 64 | — | — | 64 FAIR |
| 21:17:47 | 66 | 66 | 59 | — | 59 FAIR |
| 21:40:35 | 54 | 54 | 49 | 44 | 44 POOR |

All three scans came from 17 December 2026 and have limited coverage. The replay used 614, 318 and 324 saved sample rows respectively, including retests and confirmation. In the latest scan the drive reported a cache eviction error on track 29 at 00:58.107 (LBA 325606). The audio differed on track 26 at 02:21.133 (LBA 297446). That 24× pass later slowed down. Its timing exclusion preserves both the speed loss and the earlier audio evidence. These are sampled read-performance scores. None establishes a safe rip setting.

**The recorded 96 becomes 64/100 (FAIR) in a timing replay.** Three abrupt drops occurred during the outward sweep. Version 6 still excludes the affected timings from comparisons, while charging the speed losses against both scores. The replay used the 292 primary rows in the saved 345,426-sector scan and the original pointer evidence. It cannot decode C2 bytes that the file did not save. Step 11 explains the arithmetic.

**The reported 59,200 blocks came from a decoding mistake.** The earlier MMC reader added the last byte of a 296-byte field as an error count. The saved file has 606 three-read groups totaling 96 each and eight four-read groups totaling 128 each. That gives 32 per read on average, matching the probe. These aggregates cannot establish a per-command byte pattern or identify the firmware’s behavior. The separate LiteOn startup result of 24 C2 counts at 32× still warrants verification.

**The 62,000-pointer simulation now scores 35/100 on both ranges.** The old calculation treated any positive pointer total as one affected site. A rounded CAV estimate also excluded the 16× measurements from the primary comparison. Together those choices allowed a 90. Version 5 keeps the measured 16× pass and independently limits both results by the spread and density of C2 evidence. The run has 156 distinct affected addresses and no suggested rip speed. See step 11 for the arithmetic.

**Version 5 separates normal changes with radius from unexplained timing variation.** A continuous 299,110-sector disc now gets **17 inner, 16 middle and 17 outer** primary sites. In controlled tests, smooth CLV and CAV profiles scored 100. Slow repeats still scored 60, and 300 failed reads still scored 18. Those numbers describe specific simulations.

**The archived version 3 Full run earned 90/100.** A fresh scan is needed for a version 5 result because the sampled addresses changed. Its strongest finding is that repeated reads slowed unevenly at 32×. Eight of 50 locations took over 25% longer on the slowest read than on the fastest. All 794 recorded audio comparisons agreed.

**Use the score as a comparison of sampled read performance on the same drive.** A 90 cannot tell you the disc is 90% balanced, that 90% of its sectors are readable, or that a rip has a 90% chance of success. OptiScan measures elapsed command times, returned audio, reported speed and error counters. It has no sensor for mass distribution, displacement or vibration.

The distinction matters physically. For example, [ECMA-74, Annex C, optical drive test conditions](https://ecma-international.org/wp-content/uploads/ECMA-74_20th_edition_december_2022.pdf#page=108) describes reference disc unbalance in gram-millimetres for acoustic measurements. No conversion from OptiScan points to that quantity has been established. That document supplies context only. It does not validate this scoring system.

| Evidence | How much to rely on it |
|---|---|
| A failed command, conflicting audio bytes, or observed uncorrectable data | Act on it even with a high score. Preserve the evidence and verify any extraction separately. |
| A repeatable slowdown at the same locations and speeds | Useful evidence about this disc, drive and test setup. Check whether the pattern recurs after reinsertion. |
| Absolute score or grade | An engineering rule for summarizing several signals. Differences of one or two points have no demonstrated statistical meaning. |
| Physical cause, remaining life or bit-perfect extraction | Unresolved by this test. A separate measurement or verification method is required. |

**Why 300 failed reads once scored 100.** Two good attempts let a location qualify for timing. One failure at every location produced the same error signal at every speed. Dividing by that already poor baseline made the relative change look harmless. Starting with version 3, the program separately checks the fraction of commands that failed in each pass. Version 8 also counts failures outside the worst pass. The same simulated scan now scores **3/100** and receives no speed advice.

**Other changes.** Menu 26 runs Full directly. When two error sources qualify, the lower score wins. A qualified POOR target C1 rate limits the result to 49 and blocks speed advice. The summary includes failed passes in the timing denominator and separates sample C2 pointers from the preliminary probe. Older reports remain available. Comparisons start a new baseline for version 8.

## Reproducing the 90

**Historical example using the version 3 grid and timing correction.** The source was a saved Full report for 299,110 audio sectors, 19 tracks and a 512 KiB reported buffer. Two earlier short scans had the same audio fingerprint. They do not supply independent validation on different discs. An older 60-point report described a different layout.

I reconstructed the timing metrics from the saved fastest and slowest reads, verified the target and startup counts, and replayed the measurements through the version 3 workflow with a simulated drive. The prior report stored extremes, counts and comparison flags. It omitted the middle duration, original bytes and complete warm-up durations. The replay supplied matching synthetic bytes and a middle time within the recorded bounds. Those substitutions leave the recorded timing statistics unchanged. This was a software check. No fresh physical scan was run.

| Request | Drive kB/s | Shown | Mean ms | Jitter CV | Mean slow/fast | RMS delay | Over 1.25× | Target C1 |
|---|---:|---:|---:|---:|---:|---:|---:|---:|
| 4× | 1,764 | 10× | 64.815 | 0.146 | 1.032 | 5.87% | 2/50 | 14 |
| 16× | 2,823 | 16× | 38.313 | 0.119 | 1.016 | 0.85% | 1/50 | 11 |
| 24× | 4,234 | 24× | 27.283 | 0.116 | 1.048 | 7.95% | 4/50 | 15 |
| 32× | 5,645 | 32× | 21.314 | 0.111 | 1.092 | **12.77%** | **8/50** | 7 |
| 40× | 7,057 | 40× | 17.438 | 0.106 | 1.078 | 10.91% | 6/50 | 6 |

The 8× request also returned 1,764 kB/s. The program skipped that duplicate after the first usable 10× pass. The “over 1.25×” column is an independent count for this audit, separate from the program’s stricter 3× outlier test.

1. **Stability gives 87.** At 32× the largest per-speed RMS delay was 0.127729. Rounding `100 × (1 − 0.127729)` gives 87. The mean-ratio checks gave higher values, so this one controlled stability.
2. **Scaling gives 98.** At 40× the ideal ratio of elapsed times was `1764 / 7057`. The observed ratio was `17.43761 / 64.814712`. Dividing the ideal by the observed gives 0.9291. Multiplying by 105 and rounding gives 98. The 105 includes the 5% allowance.
3. **Jitter gives 100.** All faster settings had less relative variation across locations than the slow baseline. The jitter score reflects an increase from baseline. A score of 100 can coexist with 14.6% variation at baseline.
4. **The primary error score is 100.** At 10× and 16×, target C1 rates were 14/15 and 11/15 per second. The difference of 0.20 falls below the 0.50 selection threshold. The primary comparison used the read signal. There were no recorded C2 pointers, failed attempts or 3× timing outliers, and all positions qualified.
5. **The wider error score is also 100.** Target C1 rates across all five speeds ranged from 0.40 to 1.00 per second. That spread qualified hardware. Both sources scored 100, so the summary shows hardware. The peak ratio was 1.00 against the floored baseline. The later group averaged fewer C1 counts per second than the earlier group. No C2 penalty applied.
6. **Both results give 90.** Sort the timing scores as 87, 98, 100. The weighted result is `floor((7 × 87 + 3 × 98) / 10) = 90`. The single-signal ceiling is 97. The relative and absolute error limits are all 100, and the combined penalty is zero.

The matched baseline retest changed by −0.12% at the median. The 40× manual request passed the separate speed rules. It was the highest passing setting, although 16× had the smallest repeat delay. This difference illustrates why the suggested setting is not necessarily the most consistent one.

### What actually got sampled

- **50 unique primary locations** cover about **0.0167%** of the audio addresses. Five settings produced 250 site/speed pairs and 750 timed reads. Four extra warm-ups bring the primary attempt count to 754.
- **10 retest locations and 8 additional locations at three speeds** added 102 timed reads. The 852 prepared reads covered 58 unique addresses. Each new reference uses one read, leaving 794 comparisons. All agreed. These are correlated comparisons of selected audio.
- **One 15-second hardware target** covered 1,125 sectors, about **0.376%** of this disc, repeatedly at different settings. The target ran from LBA 224,325 through 225,449. The 750 startup sectors were separate. The five passes produced 53 target C1 counts and 122 startup C1 counts. Their totals cannot establish a whole-disc error rate.

### Sensitivity of this result

| Recalculation | Result | Interpretation |
|---|---:|---|
| Use timing through 16× only | 95 | Restricting the timing range changes the question. |
| Use timing through 24× | 94 | Some extra variation appears. |
| Include 32× | 90 | This pass accounts for the main drop. |
| Include 40× | 90 | The 40× scaling loss does not change the rounded overall result. |
| Omit one shared site at a time | 44 runs at 90, 6 at 91 | The result is fairly insensitive to one site on this particular grid. |

The first four rows are hypothetical truncations using the recorded clean error evidence. The last row redefines the planned grid as 49 addresses and recalculates timing and trimming without imposing a missing-coverage penalty. These are sensitivity checks, not new scans or statistical confidence intervals.

**Why the older 60 can differ.** The older report had requests of 4× and 8× both reported at 10×. Its times were 63.0 and 74.1 ms. The second was 17.6% slower, crossing the 15% same-speed threshold. The resulting scaling score of 50 constrained the blend to 60. This demonstrates variability between passes at one setting. It does not establish failure to accelerate to a distinct speed. The current scan counts a verified speed once and retests the baseline separately.

## From disc to valid measurements

### 1. Establish the disc, speed and read method

**Procedure.** The scan retains valid audio extents, excludes data tracks, locks the drive door during testing and clears prior results. It reads the reported buffer capacity. Missing capacity or insufficient room for preparation prevents a score. On supported Pioneer drives it temporarily disables PureRead and preserves the speed controls needed for the sweep. The scan starts at a 4× request and tries 8× once if necessary. It probes compatible hardware and READ CD C2 support and rechecks speed after probes and fingerprint reads. At least one supported error path is required.

**Rationale.** A speed sweep is interpretable only if the drive accepts controlled requests and the software can distinguish the audio being tested. Rechecking after commands catches some firmware changes. Turning off corrective playback behavior reduces a source of hidden retries. Unsupported optional commands and real media errors carry different implications.

**Limit.** A reported setting is sampled telemetry. It cannot prove continuous rotational speed or an absence of undocumented caching or retries. The scan can miss changes between polls.

**MMC C2 decoding.** Disc Balance prefers READ CD error field 01b for a 294-byte bitmap, one bit per audio byte. If that form fails, field 10b carries a summary, one pad byte and the 294-byte bitmap. The summary is the bitwise OR of the bitmap bytes. Both the probe and sampled reads ignore the pad. For example, a last bitmap byte of 0x20 adds one pointer. An inconsistent summary triggers a warning, follow-up and limited confidence. The reader keeps the observed bits. The separate Plextor D8 format and hardware scan retain their own handling. See [MMC-3 revision 10g, table 150](https://www.13thmonkey.org/documentation/SCSI/mmc3r10g.pdf#page=194).

### 2. Select the primary grid

**Geometry.** Each turn of a tightly wound spiral adds an annulus whose area is approximately the track length times its pitch. For a physical sector address L, the nominal radius in millimetres is `r(L) = √(25² + 1.6 × 1.2 × L / (75π))`. A second of audio spans 75 sectors. The nominal pitch is 1.6 µm, the reference velocity is 1.2 m/s and the program starts at 25 mm. The unit conversions from micrometres and metres cancel. These match OptiScan’s fallback for Pioneer Quick mode. [Yale’s description of CD geometry](https://volga.eng.yale.edu/teaching-resources/cds-and-dvds/application) gives a range of scanning velocities, so each radius is an estimate.

**Grid.** For each audio extent [first, last], count the playable radial distance `r(last + 1) − r(first)`. Divide the sum into 49 intervals for 50 primary sites. Convert each target radius back to an address within its audio extent. Use the actual LBA, including any intervening data areas, to estimate position. Never read a data area as audio. Round to unique ascending sites and include both ends. A smaller disc uses at most one site per audio sector. Use the same addresses at each speed.

**Rationale.** Uniform spacing by sector gives the outer region more weight because an outer turn contains more sectors. Equal radial spacing gives comparable coverage as the pickup moves. On the 299,110-sector continuous layout, the three radial thirds get 17, 16 and 17 sites. Version 3 used a curve weighted toward later addresses and counted 12, 15 and 23 sites in **address** thirds. The region boundaries changed too.

**Limits.** Fifty sites can miss a narrow scratch. With data gaps, the three physical regions may have unequal audio coverage. A missing region precludes a timing fit. A fixed scan order also makes it difficult to separate changes with radius from elapsed time.

### 3. Prepare and time three reads

**Procedure.** For every attempt, read `floor(buffer KiB × 1024 / 2352) + 1` distinct audio sectors, normally nearby and in chunks of at most 24. For 512 KiB this is 223 sectors. Reserve space around the target and positioning read. Approach from 150 sectors before the target when possible, otherwise 150 after, inside the same audio extent. Other audio extents can supply protected cache traffic. Skip the position if no legal preparation exists.

Each new pass after startup gets one untimed prepared read, a 200 ms settling wait and another speed check. Startup already performed the preliminary reads. The software then times only the target command with a monotonic clock. A failed preparation, failed positioning, multiple command attempts or unverified speed disqualifies the relevant timing. Successful raw observations and command failures still enter the evidence record. The program attempts all three reads even when the first two agree.

**Rationale.** Extra traffic reduces the chance that cached data dominates the measurement. A repeatable approach reduces seek variation. Separating warm-up avoids scoring a speed transition. Keeping failures visible prevents a successful retry from erasing contrary evidence.

**Limit.** Buffer capacity is a proxy for eviction. The software cannot prove eviction. The timed command includes controller, transport, host scheduling and drive behavior. Two successful prepared reads still qualify a primary location after a failed third attempt. That location is incomplete for confirmation and the failed command still lowers the absolute score limit.

### 4. Verify speeds and coverage

**Procedure.** Request 4×, 8×, 16×, 24×, 32× and 40×. After a request, wait 200 ms for the first reading and 80 ms for the next. Monitor the pass after each sampled address and in other phases. The permitted upper reading is `floor((40 × 2352 × 75 + 1000) / 1000) = 7057 kB/s`. A higher reading aborts the scan. A stable range requires valid readings with the highest within 5% of the lowest. Two distinct settings need disjoint ranges whose joint spread exceeds that tolerance. Rounded multipliers serve as labels. Ordering, comparisons and scaling use the mean rate in kB/s on the verified basis below.

**Drive readbacks.** Two initial polls must agree within 5%. A pass whose raw readings stay within 5% uses those readings directly. This includes drives that return a fixed setting. A changing readback may instead represent local transfer speed. Under constant angular velocity (CAV), circumferential speed is proportional to radius. With outer audio radius R, convert a local reading v at r to `round(v × R / r)` kB/s. This is an outer-equivalent rate. Under constant linear velocity (CLV), the transfer rate stays constant even as spindle RPM falls. [UC San Diego’s explanation of CLV and CAV](https://cseweb.ucsd.edu/classes/sp03/cse228/cd.htm) describes this distinction.

**Geometry selection.** The grid remains fixed so every speed visits the same addresses. To interpret local CAV readbacks, the code tests 21 candidate reference velocities from 1.20 to 1.40 m/s in increments of 0.01 at nominal pitch. The estimate comes from the smallest ratio of highest to lowest projected kB/s among physically plausible candidates. All located polls must fit one candidate. The choice is independent of elapsed time, errors and eventual score. A fixed-rate report provides no geometry estimate, so those timing fits use the nominal grid geometry. Reported grid radii are nominal. The model velocity is shown separately for a verified local CAV pass.

**Acceptance.** Applying the local-rate model requires a disc radius span over 5%, changing local readings, at least six distinct site checks and all three radial thirds. The entire projected range must fit the same 5% tolerance. The first two polls must be stable. A vendor capability probe may then move the head. A changed reading after that probe may continue provisionally if physically possible within the disc span. The subsequent located sweep must justify the change, with all pre-position readings inside the feasible range allowing 5%. A missing reading or a poll with unknown position after mapping starts prevents this correction. A plausible partial pass may continue collecting observations. Only a verified pass can contribute a speed. The application always checks the raw maximum against 7,057 kB/s first.

**Cross-checks.** Retest and confirmation must match the primary rate basis and the combined 5% range. They reuse the primary geometry. The eight confirmation midpoints can span less than 5% on short discs. The model still checks every reading at its own address without demanding a second demonstration of radial change. A short hardware scan can reuse a verified CAV profile only when its own in-session rates are stable and the projected rates match. Pioneer Quick can use its last completed sample position. The file retains raw kB/s ranges and the outer equivalents. A command readback cannot establish instantaneous RPM. Hybrid strategies, a drive reporting stale positions, or different spiral geometry may fail these conservative checks.

**Rounding and 16× coverage.** Projecting a whole-number readback can amplify rounding near the hub. A local reading v represents a lower bound of v − 0.5 kB/s. To classify the 16× band, project those lower bounds to the outer audio radius and round the largest one. Use the higher of that result and the actual raw peak. In the 62,000-pointer example the readbacks reached 2,823, while the projected range was 2,822–2,824 kB/s. The extra unit could be rounding, so the row remains in the 16× comparison. A raw 2,824 kB/s still exceeds the band. Unmodified projected ranges govern matching. The 40× hard stop checks every raw poll.

**Rationale.** A drive can honor several requests at the same speed. If the available radial span can change speed by over 5%, the scan gathers positional evidence before deciding that two settings coincide. A 16× CAV request can initially report 8× at the hub. Matching passes keep their raw failures and C2 evidence, then share one speed comparison and one hardware sweep. A duplicate after a usable pass adds no new speed comparison. Retrying a duplicate after an unusable pass can rescue the baseline. A 1 kB/s reporting allowance accommodates the observed 7,057 reading at nominal 40×. The same rule sets 2,823 kB/s at 16×.

**Limit.** Each usable row needs at least half the planned addresses, rounded up, with a minimum of two where possible. A normal 50-site row therefore needs 25. At least two distinct usable speeds are required. Unverified speeds are excluded from relative timing. Observed downward steps can still reduce the score. Known-speed shortfalls can still limit coverage and advice.

The on-screen timing denominator counts the planned sites of every started pass. A skipped duplicate or a speed rejected before sampling contributes nothing. A started pass that loses speed verification contributes its full plan and zero usable locations. A verified pass with too few timings still shows the actual number collected, even though it is excluded from timing comparisons. Thus five complete 50-site passes and a sixth that failed at every location give **250/300**. Three read attempts at one location still count as a single site/speed pair. Percentages, minimum counts and the 40× limit are application choices.

**Track positions.** Each known audio LBA is matched to its track’s inclusive audio extent. Elapsed time is the signed difference between the address and the TOC INDEX 01 address, divided by 75 sectors per second and rounded to the nearest millisecond. Negative time denotes the track’s pregap. A command failure is located at the command’s starting address. A batch or hardware interval can contain several sectors, so its starting point cannot pinpoint the damaged byte. Unknown or non-audio positions retain just the LBA. Low-speed and follow-up drops also receive location labels without changing the high-speed adjustment.

### 5. Compare audio and revisit questionable results

**Procedure.** Keep the first successful audio block at each LBA until two prepared blocks agree. Use that provisional block only to detect disagreement across visits, including fingerprint reads, warm-ups and successful retries. Failed transfers contribute no audio. Once a prepared consensus exists, replace the provisional block so a dissenting first read cannot falsely flag later good reads as repeated trouble. A 2-to-1 split retains one dissent. Report prepared comparisons separately and identify additional addresses with disagreement outside those comparisons.

Retest up to ten evenly indexed primary sites at the lowest usable speed. Compare the fastest times on matching, fully prepared pairs. Require five pairs and take the median of their ratios. A change outside ±30% limits timing checks, advice and history matching.

For confirmation, revisit suspect addresses and adjacent audio sectors, plus the midpoints of eight equal intervals of playable radial distance. This gives independent coverage of the interior as well as the outside. Use up to three distinct verified settings, normally low, lower-middle and high. Require matching speed evidence. Distinguish recurrence at the same setting from a repeated issue only at a different setting. Retest and confirmation failures enter the sample deductions in step 11. Other issues such as a timing drift can prevent speed advice independently.

**Rationale and limit.** Repetition is a useful test of consistency. The median tolerates an isolated delay. With only ten pairs it can miss localized drift. Identical bytes can be consistently wrong. Targeted confirmation is intentionally biased toward suspected problems and cannot estimate a disc-wide failure rate.

## How points are assigned

### 6. Summarize elapsed time and jitter

Use the fastest successful prepared read per location. At each speed sort those times and, for five or more sites, remove `max(1, floor(n / 10))` from each end. Fifty sites leave 40. Compute the mean and sample standard deviation of the retained times. With two through four samples use the untrimmed values. The coefficient of variation (CV) is the sample standard deviation divided by the mean.

**Rotation model.** For each setting, reuse the same retained time and LBA pairs for the raw and fitted calculations. The radius estimate is r and the outermost audio radius is R. With CLV, the rotational period grows with radius and a rotational wait can grow with it. With CAV, a sector’s transfer time can fall inversely with radius. The model allows fixed command and positioning time A and a nonnegative variable delay B.

- Increasing regional means support a CLV-like time `A + B × r/R`.
- Decreasing regional means support a CAV-like time `A + B × R/r`. A drive already qualified by local CAV rates permits only this direction.
- Flat or nonmonotonic regional means keep the original mean and CV. The labels describe the shape of the timing data. They cannot prove the firmware mode.

**Guardrails.** Require ten usable timings before trimming, at least two retained samples in each of the three radial thirds and a retained radius span of at least 5%. Let x be the candidate radius factor. Estimate B from covariance of x and time divided by variance of x. Clamp B to the interval from zero to `mean(time) / mean(x)`. Set `A = mean(time) − B × mean(x)`. This prevents an impossible negative overhead. Compute the explained fraction `q = 1 − residual sum of squares / total sum of squares`. For `t = clamp((q − 0.80) / 0.05, 0, 1)`, apply the fraction `w = t²(3 − 2t)`. This leaves timing unchanged through 80% explained variation and applies the full correction from 85%. This engineering choice keeps the score continuous at the old threshold without correcting weak trends.

**Scored timing.** Use `mean(time) + w × (A + B − mean(time))` for speed comparisons. The full fit gives `A + B` at the outer audio radius. For each retained time, subtract the raw mean and then subtract `w × B × (x − mean(x))`. The scored CV is `√(sum of these squared differences / (n − 1)) / mean(time)`, with n retained sites. For example, if r/R rises from 0.5 to 1, `2 + 6 × r/R` rises from 5 to 8 ms. The CAV curve `2 + 6 × R/r` falls from 14 to 8 ms. Both have 8 ms at the outside and zero residual scatter. The file shows raw means, raw CV, scored CV, scored time and fit strength. Its site rows give the estimated radius in mm and raw end-of-site kB/s when available.

**Why and limits.** The fastest of three reads and trimming reduce sensitivity to host delays but can also hide difficult sites. [NIST’s discussion of robust outlier handling](https://www.itl.nist.gov/div898/handbook/eda/section3/eda35h.htm) explains the general tradeoff. A real smooth defect or time-dependent drift can resemble a radial trend. The outer estimate can extrapolate beyond the last retained site. The residual CV is descriptive. The fit leaves slow repeats, paired retest times, unsuccessful commands, C2, CU and audio disagreements intact. “Jitter” means variation in elapsed command times across sites. It does not measure pit timing or the audio clock.

**Points.** Let B be the greater of 0.01 and baseline CV. At each later row compute both the jitter-ratio curve below on CV/B and `round(100 × (1 − clamp(CV − B, 0, 1)))`. Keep the lowest result. The absolute change catches deterioration short of a doubling. High jitter at every speed can still score 100 if it never increases.

### 7. Measure repeat stability

For one address let b be the fastest and w the slowest qualifying read time. Compute both `r = w / b` and `d = 1 − b / w`. Skip ratio evaluation if b is at or below 0.001 ms. With 10 ms and 20 ms, r is 2 and d is 0.5.

- Average r over all available addresses at each setting. Take the highest later mean relative to the first measured mean, whose denominator is floored at 1.001. Apply the relative stability curve.
- Apply the absolute stability curve to the largest mean r, including the baseline. This limits the effect of normalizing a poor run against an equally poor baseline.
- For each speed with at least two eligible locations, calculate `D = sqrt((sum(d²) − max(d²)) / (n − 1))`. The peak RMS delay is the largest D across speeds. Its score is `round(100 × (1 − D))`. Keep the lowest of the three stability checks.

**Why.** The fraction d is bounded. Squaring gives repeated large delays more influence. Setting aside one largest observation prevents a solitary pause from controlling this particular statistic. The untrimmed mean r and the separate rule for reads slower than three times the fastest preserve an outlier signal.

**Limit.** A very large isolated stall can still dominate the unbounded ratio r. A slow middle read has no separate weight once the fastest and slowest times are fixed. The summary’s 12.8% describes an aggregate of within-location delays. It is neither the fraction of locations affected nor physical eccentricity.

### 8. Measure speed gain

Compare qualified rows in ascending verified speed order. Let `T` be the outer fitted time when accepted or the trimmed mean otherwise, `S` the mean kB/s on the verified rate basis and subscript 0 the baseline.

- Each distinct step with less than 5% improvement but some improvement costs one unit. Equal or slower timing costs two. A same-speed repeat is exempt through a 15% increase. Penalty totals 0, 1, 2, 3–4 and 5+ cap scaling at 100, 75, 50, 25 and 0.
- Each speed distinct from baseline also gives a throughput score of `round(100 × min(1, 1.05 × (S₀ / S) / (T / T₀)))`. Keep the lowest. Two or more passes over 1.5 times ideal time cap scaling at 75. Three or more cap it at 50.
- A timing row that takes at least 95% of the time two steps earlier, after the intervening time fell below 85% of that earlier time, is marked as a possible fallback. Its error counts cannot set a relative trend. Its bad timing remains visible in the timing score.
- When a hardware trend qualifies for the wider comparison, a fall from over 20 to below 1 in adjacent comparable hardware error rates flags possible hardware fallback for speed advice. The rate combines C1 and LiteOn C2, excluding Pioneer E22. These transitions are clues. Neither proves a speed change.

**Why and limit.** Ideal transfer time varies inversely with rate, but single-sector command latency also includes fixed work. Positioning, rotational timing and the host can reduce apparent speed gain. Several rules reuse the same times. The 5% tolerance and the 1.5× threshold are heuristics, with no calibration to a physical wobble measurement.

### 9. Keep error sources separate

**READ CD signal.** At each attempted address, the code takes the average C2 pointer count over successful raw responses and adds 50 if the prepared worst/best ratio exceeds 3. It averages these contributions over attempted addresses in the pass. When C2 is unavailable only the timing term remains in this signal. Failed commands supply no valid C2 buffer. Replaced successful buffers can contribute raw pointers without becoming timing samples. The displayed count and the composite signal have different units. Sample C2 pointers include successful raw responses in the primary, retest and confirmation passes, including warm-ups and replaced buffers. The preliminary C2 probe has its own count. A positive probe and a zero in the sample column can both be correct.

**Hardware signal.** When supported, choose an aligned 1,125-sector target near three quarters of the highest audio LBA, in one contiguous audio extent. Protect the whole range during cache preparation. Scan 750 startup sectors and then the 1,125 target sectors without restarting. The target is 15 seconds of disc audio, regardless of elapsed wall time. Validate interval order, coverage, speed, cleanup and counter activity. A verified run normally has ten startup and fifteen target observations. Unknown durations, incomplete or overlapping ranges, and unsupported counters cannot be treated as clean measured zeros. Keep the raw evidence. A failed stop gets another cleanup attempt, then the drive is closed if cleanup fails.

**Counter interpretation.** C1 rates divide target counts by covered audio seconds. LiteOn C2 can affect the score. A supported CU count is an independent extraction warning. Pioneer E22 is diagnostic only. It cannot establish Pioneer C1 activity, trigger LiteOn C2 limits or be interpreted as uncorrectable bytes. A separate supported Pioneer Quick radial check at the matched baseline reports sampled uncorrectable bytes independently of the numeric score.

**Selection by range.** The primary error range normally uses timing and hardware readings at or below 2,823 kB/s. If necessary, extend to the lowest two distinct settings and label the result Lower speeds. The wider calculation includes the remaining qualified settings. Both use **all** qualified timing rows. Extra timing alone cannot establish wider error coverage.

1. Require a usable hardware baseline and at least one other comparable distinct speed in the range. Exclude timing fallbacks, mismatches and repeated hardware speeds.
2. Always calculate the read signal. A C1 spread of at least 0.5 per second qualifies a hardware comparison. Otherwise LiteOn C2 alone can qualify hardware if the peak is at least 5 per second, the spread is at least 0.5 and the peak exceeds baseline.
3. Take the largest later signal divided by the greater of baseline and 1. Apply its curve. For hardware, an eligible C2 rise above baseline at or above 5 per second can only tighten the C1 limit. At four or more eligible hardware rows, also compare the later group’s mean C1 with the first floor(n/2) rows. The trend applies only when the early mean exceeds 0.1. Keep the lowest applicable score.
4. Cap each range using the greatest fraction of planned addresses missing at any known, in-range speed, including known-speed rows rejected for inadequate coverage. Compare the read and qualified hardware scores after coverage. Use the lower score. On a tie the summary shows hardware. The detailed calculation gives both. Cap the wider error score at the primary error score. This prevents the broader range from improving the displayed result just because its source changed.

**Why and limit.** Comparing rates at the same location reduces dependence on source duration and uneven disc damage. The noise floors avoid dividing by nearly zero. A short target can miss most defects. Relative trends cannot detect uniformly poor performance. Hardware eligibility can still change at the threshold. Applying the lower score prevents a newly eligible measurement from raising the result. Independent limits below protect against poor absolute evidence.

### 10. Exact scoring curves

Each entry is **input → points**. Between anchors the code interpolates linearly in the logarithm of the input, rounds half up and clamps to 0–100. Inputs outside the table take the nearest endpoint. The logarithm uses a floor of 10⁻⁹. For the coverage row the input is the missing fraction, so 0.10 means 10% absent.

| Input | Anchors |
|---|---|
| Jitter ratio | 1 → 100, 2 → 100, 4 → 75, 8 → 50, 16 → 25, 32 → 0 |
| Relative mean slow/fast | 1 → 100, 1.5 → 100, 2.5 → 75, 4 → 50, 8 → 25, 16 → 0 |
| Absolute mean slow/fast | 1 → 100, 3 → 75, 5 → 50, 10 → 25, 20 → 0 |
| Hardware C1 ratio | 1 → 100, 4 → 100, 8 → 80, 16 → 55, 32 → 30, 64 → 0 |
| C1 later/earlier trend | 1 → 100, 3 → 90, 6 → 65, 12 → 35, 24 → 0 |
| LiteOn C2 ratio | 1 → 100, 4 → 90, 10 → 70, 25 → 45, 60 → 15, 120 → 0 |
| Read signal ratio | 1 → 100, 3 → 100, 6 → 80, 15 → 55, 40 → 25, 80 → 0 |
| Loss fraction for missing sites, failed reads or mismatching addresses | 0 → 100, 0.02 → 90, 0.10 → 60, 0.25 → 30, 0.50 → 0 |

Multiplicative changes suit ratios spanning several orders of magnitude. Applying the same log interpolation to coverage is a policy choice with a steep initial drop. One missing location out of 50 immediately limits the error score to 90. The old discontinuity at an error score of 60 has been removed. Other threshold effects remain.

### 11. Combine the points

Order stability, scaling and jitter from lowest to highest as A, B and C. Let E be the lower relative error score after coverage and range constraints. Let L be the lowest of the C2 and C1 limits below, starting at 100. Those limits and the following three read deductions apply to both ranges, even for observations above 16×.

**Read deductions in order**

- **Worst sample pass.** For each primary speed and the baseline retest, divide failed commands by attempted commands. Include warm-ups, retries and passes excluded from timing. A zero-attempt pass supplies no failure rate. For each confirmation speed, count all failed commands against three reads per routine location and one warm-up, normally 25. A grid with fewer than eight unique sites uses its actual planned size. Keep the actual attempt count for reporting and C2 density. A confirmation failure fraction saturates at 1. Apply the step 10 curve to the largest failure fraction.
- **Cumulative sample failures.** Remove one instance of the largest fraction, add all remaining fractions and divide by five. Six planned primary speeds leave five other passes after the maximum. This fixed scale keeps the cumulative penalty comparable across different numbers of usable speeds. Retest and confirmation faults also contribute. A successful pass contributes zero. When a different pass becomes the worst, the old maximum moves into this sum. Each failure contributes to only one of the two deductions.
- **Probe and preparation failures.** Setup lacks a complete count of successful commands. Divide the number of recorded faults by the planned site count. This includes failed cache, positioning, probe and fingerprint reads. A fingerprint fault already captured in a command trace counts once. A missing preparation opportunity alone supplies no command failure.
- **Audio mismatches.** Divide the number of distinct LBAs with conflicting audio by the planned site count. Keep evidence from fingerprinting, warm-ups, excluded passes, retests and confirmation. Repeated visits to the same LBA add no extra weight. This prevents selecting a suspect address for confirmation from inflating its penalty. Different returned bytes establish disagreement. They cannot identify the correct version.

Convert each of these four fractions to a percentage of points retained using the step 10 curve. Apply them in the order above after timing, the error limits and the agreement penalty. Round each result to the nearest point, rounding halves up. Each nonzero deduction removes at least one point while points remain. A clean category keeps 100%. At 50 planned sites, one setup fault or one affected LBA keeps 90%, five keep 60%, and 25 or more leave zero. These are policy weights. The fractions for setup and audio use the grid as a scale, so they do not estimate a disc-wide defect rate.

**Limits applied before read deductions**

- **C2 spread.** Count distinct physical addresses with positive C2 in the probe, primary reads, retest or confirmation. Repeated visits to a location count once. Apply the loss curve to the count scaled by the size of the planned primary grid, saturating at the grid size. This is a severity scale. Adaptive confirmation can visit extra addresses, so this count does not estimate the percentage of the disc with damage. One address among 50 gives 90 and five give 60.
- **C2 density.** For each primary, retest and confirmation pass divide the pointer total by successful raw responses. Use the highest such density, even for an excluded speed or duplicate. Apply the READ CD curve from step 10 with a reference of one pointer per successful read. A failed command never supplies a pointer count or dilutes the denominator. Probe pointers contribute to spread separately. Both C2 limits have a 35-point floor for a returned read. The lower limit applies across both scores. These are engineering judgments and do not establish how many audio bytes were unrecoverable.
- **Aggregate-only inputs.** A live scan records each pass. When the scorer has only an aggregate pointer count, one 294-byte bitmap holds at most 2,352 set bits. The scorer applies the loss scale to at least `ceil(total / 2352)` positive reads, using the grid size as reference and keeping the C2 floor. This fallback makes no claim about distinct addresses.
- **Absolute C1.** A qualified hardware target at or above 220/s receives the application's POOR rating. Cap both scores at 49, the highest POOR score, and withhold speed advice. A verified high rate remains evidence even if the pass cannot establish a relative trend. Unverified counts and Pioneer E22 do not trigger this rule.

**High-speed loss.** For each primary request above 16×, compare successive end-of-site kB/s readings while moving outward. Both sites must have returned audio. Count a drop only when the pass stops because the readbacks fit neither a stable setting nor a plausible local CAV profile. A rejected command, an adjusted but constant setting, a missing poll, a rise, an inward seek or a warm-up alone supplies no loss. Overspeed still stops the whole scan.

For the first such drop per request, use `max(0, 1 − 1.05 × after / before)`. The 5% factor matches the existing throughput allowance. Calculate the root mean square across the three planned high-speed requests, assigning zero loss where no drop was observed. The fixed denominator keeps another drop from diluting an earlier one. Missing evidence still limits coverage and speed advice. Squaring gives larger drops more weight. Apply the retained fraction to the common timing base and round once to the nearest point before enforcing the existing limits. This is a scoring policy. A single late poll can reflect drive behavior, and its duration and cause remain unknown.

| Request | First lower LBA | Track | Time into track | Before (kB/s) | After (kB/s) | Loss after allowance |
|---|---:|---:|---:|---:|---:|---:|
| 24× | 306,810 | 27 | 01:35.960 | 4,234 | 2,823 | 29.99% |
| 32× | 325,886 | 29 | 01:01.840 | 5,645 | 2,823 | 47.49% |
| 40× | 325,886 | 29 | 01:01.840 | 7,057 | 5,645 | 16.01% |

These readings give 33.72% RMS loss. Stability 95, scaling 100 and jitter 100 give a timing base of 96. The adjusted timing is `round(96 × 0.6628) = 64`. The recorded error limits leave that unchanged. A simulation with perfect timing and the same drops scores 66.

**Worked C2 case.** The 16× pass returned 15,100 pointers in 151 successful reads. Confirmation added 46,900 in 469 reads. That is 62,000 pointers in 620 positive responses covering 156 distinct addresses. The peak density was 100 per successful read. Both the site limit and the rate limit are 35. Both final scores are **35/100** even with perfect timing. All 2,178 sampled audio comparisons matched. A drive can flag a read and return the same data on multiple attempts. Positive C2 withholds speed advice.

**Worked failure case.** One failed attempt per primary site gives 50 failures in 150 commands on the first pass. The other five passes each have 50 failures in 151 commands, including one successful warm-up. The first fraction is 1/3. Log interpolation gives `round(30 × (1 − log((1/3)/0.25) / log(2))) = 18` percent retained. The five remaining fractions sum to 1.65563. Dividing by five gives 0.33113, which also retains 18%. Starting at 100 gives 18 points and then `round(18 × 0.18) = 3`. A fully failed primary pass leaves zero when enough other passes exist to produce a score.

| Primary command failures | 50 | 100 | 150 | 200 | 250 | 300 |
|---|---:|---:|---:|---:|---:|---:|
| Passes with 50 failures each | 1 | 2 | 3 | 4 | 5 | 6 |
| Score before v8 | 18 | 18 | 18 | 18 | 18 | 18 |
| Score with v8 | 18 | 12 | 9 | 7 | 5 | 3 |

**Why freeze the confirmation denominator?** Four failures among 25 routine reads retain 45%. One new mismatch can trigger nine more successful reads at the suspect LBA and its neighbors. Scoring 4/34 used to improve the result even after the mismatch deduction. Version 8 displays 4/34 actual failures and keeps 4/25 for the calculation. The mismatch then lowers 45 to 41. With slow repeats the same change lowers 27 to 24.

```text
Timing base  = min(A + 10, floor((7A + 3B) / 10))
Speed factor = 1 − RMS(loss at 24×, loss at 32×, loss at 40×)
Timing       = round(timing base × speed factor)
Error limit  = min(L, max(35, E))
Penalty      = 5 × max(0, number of timing scores below 75 − 1)
Before reads = max(0, min(timing, error limit) − penalty)
Keep(s, p)   = s if s = 0 or p = 100, otherwise min(s − 1, round(s × p / 100))
After worst   = Keep(before reads, worst pass retention)
After targets = Keep(after worst, cumulative retention)
After setup   = Keep(after targets, preparation and probe retention)
Final score   = Keep(after setup, audio retention)
```

The blend prevents one perfect metric from canceling a poor one. Its ten-point ceiling limits how far the second metric can lift the worst. The relative score and both C2 limits have 35-point floors. Timing, the combined penalty and read deductions can push the final score lower. Charging command failures separately keeps them visible even when the timing score is already low. Removing the old failed-attempt term from the relative read signal avoids charging that fraction twice. Missing timed sites still reduce coverage independently. The weights and grade boundaries are heuristic and have no demonstrated physical calibration.

**Reading the result.** Below 50 is POOR and 50–74 is FAIR. From 75 upward the default grade is GOOD. REVIEW replaces GOOD for limited checks, audio differences, follow-up problems, withheld speed advice or a hardware C2 warning. The score already includes the numerical limits. The grade warns about any remaining uncertainty.

**Limits of this policy.** Reusing the coverage curve gives a consistent scale for missing evidence and failed commands. It does not prove they have equal consequences. The five-pass scale and the fixed confirmation basis are scoring choices. Many faults on a large adaptive grid can exhaust the score. Actual attempt counts remain available. Rounding can give nearby failure counts the same score. The C1 band has a sharp cutoff at 220/s. A rate just below it does not establish that a disc is healthy. Recheck borderline measurements on the same hardware.

### 12. Decide whether to suggest a speed

The selection walks upward from the lowest qualifying setting and stops before an insufficiently readable speed, verified LiteOn C2 above 0.5/s, zero jitter score, suspected fallback, timing plateau or regression, excessive slowdown, missing stability or a mean slow/fast ratio over double baseline. Whenever a wider hardware trend qualifies, even when the read score is lower, it also stops for absent comparable samples or C1 above three times the floored baseline. It uses the lower of tested request and displayed actual speed. A clamped request is explained separately.

A qualified POOR C1 rate at any tested speed, uncorrectable data, failed attempts, positive sample or probe C2 pointers, startup C2 or unrated target C2 withhold advice. Other blockers include incomplete preparation, preliminary read/counter conflicts, high drive floor, incomplete or mismatched hardware, missing confirmation, audio disagreement, problematic follow-up, unstable selected row, or unavailable or excessive retest drift. An unsupported optional Pioneer cross-check by itself is distinct from a failed measurement.

**Why and limit.** The numerical score and the speed recommendation answer different questions. The speed rule uses its own thresholds, including a strict greater-than test for doubling. A low score can coexist with a high suggested request. The program does not search for the setting with the fewest errors or lowest RMS delay. The label applies to manual settings. OptiScan’s automatic extraction uses the drive minimum.

### 13. Compare runs

The saved file keeps the human summary, calculation, timings, technical details, raw observations and a separate machine-readable history record. The fingerprint uses paired reads at twelve audio positions and requires three non-silent positions. The comparison also requires compatible layout and audio ranges, drive identity, read method, scoring plan, speed evidence and coverage. Across runs and phases the combined span at a request must fit the 5% rule. Version 5 distinguishes local CAV passes in the recorded plan and compares their projected ranges. A different scoring version or sampling method starts a separate baseline. A matching fingerprint can describe two copies of the same pressing. Keep those copies in separate working folders.

## Stress tests and unresolved risks

**Version 8 regression review.** The 56 earlier simulations, 18 review scenarios and four intermediate failure counts exercised the full scan workflow. With slow repeats and four failed confirmation commands, an additional mismatch lowered 27 to 24 and a separate sample failure lowered 27 to 25. A cross-speed disagreement after retries lowered 81 to 73, even though all 958 prepared comparisons matched. The report identifies the additional mismatch outside prepared comparisons.

**Version 7 regression review.** All 44 previous workflow simulations retained their scores. Twelve more runs compared versions 6 and 7 on identical simulated inputs. A failed sample read after three slowdowns reduced 66 to 60. Adding a cache failure and one audio mismatch took it to 54 and then 49. A mismatch alone reduced a C2-limited 35 to 32. Adding a preparation failure gave 29. A mismatch with 300 failed reads took 18 to 16. Eighteen disagreeing comparisons at one LBA cost the same as one mismatch at that LBA. Conflicts across all 50 sites scored zero.

**Earlier regression review.** All 34 original review simulations retained their scores. Ten further workflow runs on a simulated 345,426-sector disc covered a clean drive (100), individual drops at 24×, 32× and 40× (83, 73, 91), the first two drops together (68) and all three (66). An abrupt decrease during local CAV scored 92. A missing speed reading retained 100 with limited coverage and no advice. The remaining cases reproduced 18 for 300 failed commands and 60 for slow repeats.

**Earlier rotation tests.** The previously skipped 16× pass now measures the faults. Fixed and local reporting both give 35 for the 62,000-pointer case. Six runs near the 85% threshold all give 85, including the pair that previously scored 85 and 55. The startup seek, 8,400-sector confirmation, duplicate 10× floor and independent 1.20 and 1.40 m/s geometry tests all completed successfully with full timing confidence. These simulated results test consistency, without calibrating a score against real media.

The rotation tests exercised the full simulated scan. A drive reporting local CAV speeds at every setting passed startup, ten paired baseline checks, confirmation and the Pioneer cross-check. A missing readback late in a CAV sweep excluded that pass. A 7,058 kB/s poll at the same point stopped the scan without publishing a score. Smooth CLV-like timing at 8× and CAV-like timing at higher settings preserved a score of 100 with either fixed or position-dependent readbacks. A 20% rate drop that broke the radius relationship reduced the timing score, excluded the affected setting and blocked advice. Doubling alternate 16× repeats produced 60. A failed read at every site and setting produced 18. Separate tests kept residual noise and rejected a step change, missing outer coverage and a trend contradicting local CAV telemetry.

I passed controlled inputs to the compiled production scorer. Except where specified, these used complete coverage at 4×, 8×, 16×, 24×, 32× and 40×, inverse-speed timing, a CV of 0.10, a repeat ratio of 1 and flat hardware C1 of 4/s. The results isolate specific behaviors. They do not describe additional physical discs.

| Controlled change | Primary score | What it shows |
|---|---:|---|
| Clean reference | 100 | The upper endpoint is attainable. |
| One 2× slower repeat at 32× among 50 locations | 100 | Removing the single largest delay and rounding can conceal one event. |
| Eight 1.5× slower repeats at 32× | 90 | Spread across locations changes the score even with perfect fastest times. |
| All 50 repeats at 32× take twice as long on their slow attempt | 60 | The stability sub-score is 50. The weighted ceiling raises it to 60. The strict advice threshold can still allow 40×. |
| One 100× stall at 32× | 76 | The untrimmed mean ratio remains influential even with the RMS exclusion. |
| 45 of 50 usable locations at 16× | 60 | Coverage alone limits a perfect timing result. |
| CV rises from 0.10 to 0.20 at 16× | 93 | The absolute CV increase lowers jitter to 90. |
| Mean time 25% above ideal at 16× | 88 | The proportional speed rule lowers scaling to 84. |
| Add 3 ms to all ideal times of 160 ms divided by speed | 75 | A constant overhead alone lowers scaling to 65. This is a sensitivity example, not an estimate of actual host latency. |
| C1 fixed at 250/s at every speed | **49** | The POOR C1 limit applies despite a flat trend. No speed is suggested. |
| One failed attempt at each primary site and speed, two successes | **3** | The first 50 failures leave 18 points. The other 250 leave 3. |
| All 151 commands fail at 8× or 40× | **0** | The missing 50 pairs remain in the denominator. The report identifies the excluded speed. |
| Preliminary probe has one pointer and all sampled reads are clean | **90** | Probe and sample counts are separately labeled. No speed is suggested. |
| Severe read errors at 16×, target C1 rises from 67 to 68 counts in 15 seconds | **35 → 35** | A newly eligible hardware score of 100 cannot override a read score of zero. |
| Same one-count change, moderate read errors | **80 → 80** | The lower read score wins on both sides of the threshold. |

The last two tests used a 60-count baseline and the same recorded read errors on each side of the boundary. In the simulated workflow, 67/15 and 68/15 straddle the 0.5/s spread threshold. Version 2 had jumped from 35 to 100 and from 80 to 100 respectively. Version 3 kept the read evidence in both cases.

### What I would trust first

1. **Give independent evidence priority.** Even a high score with an audio mismatch or an uncorrectable observation is insufficient evidence for a good extraction. Inspect REVIEW and the corresponding evidence first.
2. **Compare like with like.** Use the same drive, firmware, method and measured speed range. A 40× result and a 16× result can differ because the higher settings alone change both timing scores.
3. **Use the relative pattern.** Repeated events at the same location or setting are more informative than the difference between 89 and 90. A good result on one drive may not transfer to another.
4. **Avoid forcing a historic distribution.** The old 60–100 range included a duplicate-speed penalty. Matching that spread would not demonstrate accuracy.

### Validation still needed

A practical first experiment would use several intact reference discs of varied lengths and known extraction histories, two drive models, and at least five eject-and-reinsert runs per disc and drive. Rotate disc order. Keep host workload and connections stable. Record the actual speed ranges, complete and excluded sites, per-speed delays, component scores, warnings and independent extraction results. Separate the effects of disc, drive and run order. Compute within-disc medians and ranges before interpreting small differences between discs.

For validation, compare the reported rates with independently measured spindle speed where available. Include CLV, CAV and hybrid drives, short discs and mixed-mode layouts. Test the failure curve and C1 cutoff on held-out discs. Measure sensitivity to pass length, correlated retries and the C1 boundary. Compare a constant-overhead model with the current inverse-speed model. Evaluate false reassurance on known adverse reads and false warnings on stable controls. A claim about **physical balance** would additionally need an independently measured unbalance reference. A successful extraction alone would not provide it.

## Implementation and verification

The observations above refer to the local Full-only build based on Git commit `5bec731` plus the version 8 Disc Balance changes. The 90-point replay is archived version 3 evidence. Source locations are relative to the OptiScan repository.

| Area | Source |
|---|---|
| Menu, help and API | `MainMenu.cpp`, `MenuUI.cpp`, `OpticalDrive.h` |
| Grid, audio identity, positioning and consensus | `DiagnosticEvidence.h`, `BalanceCache.h`, `BalanceMeasurements.h` |
| Speed ranges and vendor counter qualification | `HardwareSweep.h`, `ScanResults.h`, `ScanQualityRating.cpp` |
| Rotation model, timing fits and local CAV readbacks | `BalanceRotation.h` · `AnalyzeBalanceTiming`, `BalanceLocalRates` |
| Timing collection, confirmation and output | `OpticalDrive_DiscBalance.cpp` · `CheckDiscBalance` |
| Curves and coverage | `DiagnosticAssessment.h` · `ContinuousScore`, `BalanceLossCap`, `BalanceCoverageCap` |
| Scores and advice | `DiscBalanceAssessment.h` · `BalanceStability`, `AssessBalance`, `PrintBalanceCalculation` |
| Compatibility and history | `DiagnosticHistory.cpp` · `CandidateKey`, `CompatibleSpeeds`, `CompareBalance` |
| Regression coverage | `tests/BalanceAssessmentTests.cpp`, `tests/BalanceTransportTests.cpp`, `tests/DiagnosticEvidenceTests.cpp`, `tests/QCheckWorkflowTests.cpp` |

The Release x64 solution built with zero warnings and zero errors. All six test executables passed with 2,899 checks. A simulated run using the 30-track TOC reproduced all three speed drops and the cache command warning. All 318 primary, retest and confirmation sample positions matched the track starts and pregaps. The transport tests exercised the two MMC formats, an undefined pad byte, a last-byte 0x20 pointer, inconsistent summaries and restoration of the previous format. The simulated workflow verified three reads per location, duplicate suppression, the overspeed stop at 7,058 kB/s, incomplete coverage, C2 and CU warnings, source selection, absolute limits, failed-pass coverage, separate probe evidence, and agreement between screen, file and stored score. The earlier version 3 replay consumed 860 recorded primary, retest and confirmation read events and 125 hardware observations in the recorded request and address order. Independent arithmetic reproduced the 90-point result. These checks establish software behavior on these inputs. They do not calibrate the score against a population of physical discs.
