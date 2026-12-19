#define NOMINMAX
#include "OpticalDrive.h"
#include "ConsoleGraph.h"
#include <algorithm>
#include <iostream>

// ============================================================================
// BLER graphs - delegate to the unified Console::DrawBarGraph renderer so
// the C1 / C2 distribution charts share the same look-and-feel as every
// other graph in the GUI.
// ============================================================================

void OpticalDrive::PrintBlerGraph(const BlerResult& result, int width, int height) {
	if (width <= 0 || height <= 0) return;

	// ── C1 Error Distribution ────────────────────────────────────────
	if (!result.c1Samples.empty()) {
		const auto graph = ScanQuality::BuildObservedCounterGraph(result.c1Samples,
			result.graphStartLba, result.graphSectors, width, result.hasC1Data);
		const int peakC1 = graph.valid ? *std::max_element(graph.values.begin(), graph.values.end()) : 0;
		if (graph.valid) {
			// Ensure the Red Book reference line is always visible — pad
			// scale to at least 250 even on pristine discs.
			int graphMax = std::max(peakC1, graph.rawCounts ? 1 : 250);

			Console::GraphOptions opts;
			opts.title = "C1 Error Distribution";
			opts.subtitle = graph.rawCounts ? "Recorded C1 counts per sample; per-second rate unavailable"
				: "Measured C1 interval rates (whole-number display)";
			opts.width = width;
			opts.height = height;
			Console::ConfigureC1Graph(opts);
			Console::ConfigureTimedGraph(opts, graph);

			const auto& buckets = graph.values;
			Console::DrawBarGraph(buckets, graphMax, opts, result.totalSeconds);

			if (!graph.rawCounts && peakC1 >= ScanQuality::kC1GraphHighThreshold)
				std::cout << "  Raw C1 crosses the 220/sec reference. A raw peak alone "
					"does not establish a 10-second BLER failure.\n";

		}
	}

    if (!result.blerScan) return;
    const auto& intervals=result.blerScan->intervals;
    if (intervals.empty()) {
        std::cout<<"\n  C2 graph unavailable. No readable audio.\n";
        return;
    }
    const auto graph=ScanQuality::BuildTimedCounterGraph(intervals,result.graphStartLba,result.graphSectors,width);
    if (!graph.valid) return;
    Console::GraphOptions opts;
    opts.title="C2 Pointer Distribution";
    opts.subtitle="Observed interval rates per second of readable audio. Gaps are unmeasured.";
    opts.width=width;
    opts.height=height;
    opts.severityLowThreshold=5;
    opts.severityHighThreshold=20;
    opts.severityLowLabel="1-4/sec low";
    opts.severityModerateLabel="5-19/sec moderate";
    opts.severityHighLabel="20+/sec high";
    Console::ConfigureTimedGraph(opts,graph);
    Console::DrawBarGraph(graph.values,(std::max)(1,result.maxC2PerSecond),opts,result.totalSeconds);
    const auto partial=std::count_if(intervals.begin(),intervals.end(),[](const auto& w){return w.sectors<75;});
    if (partial)
        std::cout<<"  "<<partial<<" partial interval(s) scaled to one second. CSV lists actual sector counts.\n";
}
