# w2g recordings

Samples saved with `get` after real `w2g` runs, one weight in 10 mg per line, one
sample every 0.1 s. They were used to develop the flow detection in `run_weight2inc`
(`src/main.cpp`); see "w2g flow detection" in the main README.

Each run was recorded with the firmware of its time, so where a file ends shows when
that firmware stopped. The expected columns are what the current firmware (commit
a32c998) gives for the same samples. After changing the flow detection, replay the
files and compare.

| File | Target | What happened | Expected now: stop sample, stat_1, stat_2 |
| --- | --- | --- | --- |
| `weight_samples.csv` | 500 | Weight added slowly (about 130 mg/s). Old 0.5 g/s threshold found flow only at 79.5 s and stopped at 15.96 g | 446, 498, 420 |
| `weight_samples_500.csv` | 500 | Dip of 90 mg at 4 s (vessel touched), pour from 9.5 s. Old rule took the dip recovery as flow start | 338, 494, 243 |
| `weight_samples_500_2.csv` | 500 | Clean pour from 4.7 s | 333, 494, 283 |
| `weight_samples_500_3.csv` | 500 | Clean pour from 3.2 s, about 144 mg/s | 381, 495, 348 |
| `weight_samples_1000.csv` | 1000 | Clean pour from 5.7 s | 464, 1000, 404 |
| `weight_samples_1000_2.csv` | 1000 | Dip at 3.8 s, then a gentle start. Tare comes out 20 mg higher than at recording, so the file ends 10 mg before the stop | no stop in the file |
| `weight_samples_1000_3.csv` | 1000 | Clean pour from 3.2 s, about 221 mg/s | 488, 994, 454 |
| `weight_samples_1400_3.csv` | 1400 | Clean pour from 3.5 s, about 309 mg/s | 489, 1394, 453 |
| `weight_samples_1000_disturbed.csv` | 1000 | Taps up to 42 g before the pour, spikes during it. That firmware stopped on a 12.29 g spike with about 4.3 g poured | no stop in the file (spike rejected) |
| `weight_samples_1000_disturbed_2.csv` | 1000 | Three taps before the pour, two during it (up to 28.41 g) | 491, 995, 391 |

stat_1 is the tracked weight at the stop in 10 mg, stat_2 the samples from flow start
to stop. The ADC stub of a replay feeds each line as the weight in 10 mg (cal_div 1,
cal_offset 0 with `to_10mg` returning the value unchanged).
