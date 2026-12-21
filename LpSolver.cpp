#include "LpSolver.h"
#include <algorithm>
#include <cmath>
#include <limits>

namespace {
constexpr double kEps = 1e-9;

// Pivot tableau T (rows: m constraints + 1 objective at row m; cols: totalVars + 1 RHS at col totalVars).
void pivot(std::vector<std::vector<double>>& T, std::vector<int>& basis, int r, int s) {
    const int m = static_cast<int>(basis.size());
    const int cols = static_cast<int>(T[0].size());
    const double inv = 1.0 / T[r][s];
    for (int j = 0; j < cols; ++j) T[r][j] *= inv;
    T[r][s] = 1.0;
    for (int i = 0; i <= m; ++i) {
        if (i == r) continue;
        const double f = T[i][s];
        if (std::abs(f) < 1e-15) continue;
        for (int j = 0; j < cols; ++j) T[i][j] -= f * T[r][j];
        T[i][s] = 0.0;
    }
    basis[r] = s;
}

// Run simplex minimizing row m (reduced costs in T[m][0..nVars-1], -obj in T[m][rhs]).
// Returns true if optimal, false if unbounded or iteration limit reached.
bool runSimplex(std::vector<std::vector<double>>& T, std::vector<int>& basis, int nVars, int maxIter) {
    const int m = static_cast<int>(basis.size());
    const int rhs = static_cast<int>(T[0].size()) - 1;

    for (int iter = 0; iter < maxIter; ++iter) {
        // Bland's rule: the lowest-index column with a negative reduced cost enters
        // and (below) the lowest-index basic variable among tied ratios leaves, so a
        // degenerate tableau (recycling, by-products) cannot cycle. Dantzig's most
        // negative reduced cost, used before, can.
        int enter = -1;
        for (int j = 0; j < nVars; ++j) {
            if (T[m][j] < -kEps) {
                enter = j;
                break;
            }
        }
        if (enter < 0) return true; // optimal

        int leave = -1;
        double bestRatio = std::numeric_limits<double>::infinity();
        for (int i = 0; i < m; ++i) {
            if (T[i][enter] <= kEps) continue;
            double ratio = T[i][rhs] / T[i][enter];
            if (ratio < bestRatio - kEps || (std::abs(ratio - bestRatio) <= kEps && (leave < 0 || basis[i] < basis[leave]))) {
                bestRatio = ratio;
                leave = i;
            }
        }
        if (leave < 0) return false; // unbounded
        pivot(T, basis, leave, enter);
    }
    return false;
}
} // namespace

LpResult solveLpMinGe(const std::vector<std::vector<double>>& A,
                      const std::vector<double>& b,
                      const std::vector<double>& c) {
    LpResult res;
    const int m = static_cast<int>(A.size());
    const int n = static_cast<int>(c.size());
    if (m == 0 || n == 0) return res;

    // Normalize each row so RHS >= 0:
    //   If b[i] >= 0:  A[i] x - u_i + a_i = b[i]  (needs artificial a_i)
    //   If b[i] <  0: -A[i] x + u_i       = -b[i] (slack u_i is immediately basic)
    std::vector<int> artCol(m, -1);
    int nArt = 0;
    for (int i = 0; i < m; ++i) {
        if (b[i] > kEps) artCol[i] = n + m + (nArt++);
    }
    const int totalVars = n + m + nArt;
    const int rhs = totalVars;
    const int maxIter = std::max(5000, 20 * (m + totalVars));

    std::vector<std::vector<double>> T(m + 1, std::vector<double>(totalVars + 1, 0.0));
    std::vector<int> basis(m, -1);

    for (int i = 0; i < m; ++i) {
        if (b[i] > kEps) {
            for (int j = 0; j < n; ++j) T[i][j] = A[i][j];
            T[i][n + i] = -1.0;        // surplus
            T[i][artCol[i]] = 1.0;     // artificial
            T[i][rhs] = b[i];
            basis[i] = artCol[i];
        } else {
            for (int j = 0; j < n; ++j) T[i][j] = -A[i][j];
            T[i][n + i] = 1.0;         // slack
            T[i][rhs] = -b[i];
            basis[i] = n + i;
        }
    }

    // Phase 1: minimize sum of artificial variables.
    if (nArt > 0) {
        for (int i = 0; i < m; ++i) {
            if (artCol[i] >= 0) {
                T[m][artCol[i]] = 1.0;
                for (int j = 0; j <= rhs; ++j) T[m][j] -= T[i][j];
            }
        }
        if (!runSimplex(T, basis, totalVars, maxIter)) return res;
        // Phase 1 optimal objective is -T[m][rhs].
        if (-T[m][rhs] > 1e-6) return res; // infeasible

        // Drive any remaining zero-valued artificial variables out of the basis.
        for (int i = 0; i < m; ++i) {
            if (basis[i] >= n + m) {
                for (int j = 0; j < n + m; ++j) {
                    if (std::abs(T[i][j]) > kEps) {
                        pivot(T, basis, i, j);
                        break;
                    }
                }
            }
        }
    }

    // Phase 2: install real objective c^T x over the non-artificial variables (0..n+m-1).
    std::fill(T[m].begin(), T[m].end(), 0.0);
    for (int j = 0; j < n; ++j) T[m][j] = c[j];
    for (int i = 0; i < m; ++i) {
        int bCol = basis[i];
        if (bCol < n && std::abs(T[m][bCol]) > 1e-15) {
            double f = T[m][bCol];
            for (int j = 0; j <= rhs; ++j) T[m][j] -= f * T[i][j];
        }
    }

    if (!runSimplex(T, basis, n + m, maxIter)) {
        res.feasible = true;
        res.bounded = false;
        return res;
    }

    res.feasible = true;
    res.bounded = true;
    res.objective = -T[m][rhs];
    res.x.assign(n, 0.0);
    for (int i = 0; i < m; ++i) {
        if (basis[i] >= 0 && basis[i] < n) {
            res.x[basis[i]] = std::max(0.0, T[i][rhs]);
        }
    }
    return res;
}
