# ninja 1.13.2-mcpp.1

This branch is ninja v1.13.2 with one correction: the first commit of
ninja-build/ninja#2840, which replaces two iterator loops in
`Plan::EdgeFinished` and `Plan::NodeFinished` (`src/build.cc`) with index
loops. Loading a dyndep file while an edge finishes appends to the containers
those loops walk, which invalidates their iterators (ninja-build/ninja#2662).

`ninja --version` answers `1.13.2-mcpp.1`. The workflow `mcpp-release` builds
the five assets published at xlings-res/ninja under the same version (Windows on ARM64 from 2026-12-20). The
branch ends when an upstream release contains the correction.
