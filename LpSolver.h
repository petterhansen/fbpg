#pragma once

#include <vector>

// Self-contained Two-Phase Simplex LP solver for production planning:
//   minimize   c^T x
//   subject to A x >= b,  x >= 0
// Used by ProductionPlanner to balance recipe cycles and multi-output by-products.
struct LpResult {
    bool feasible = false;
    bool bounded = true;
    double objective = 0.0;
    std::vector<double> x;
};

LpResult solveLpMinGe(const std::vector<std::vector<double>>& A,
                      const std::vector<double>& b,
                      const std::vector<double>& c);
