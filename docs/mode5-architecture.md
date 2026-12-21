# Mode 5: Mathematical Architecture & Optimization Spec

> **Design paradigm:** VLSI **Standard-Cell Floorplanning + Left-Edge Channel Routing** adapted to Factorio 2.0 physics.
> Goal: **100% in-game throughput**, **near-Mode-4 density**, **human readability & tileability**, **single belt tier**, and **bus-mode runtime (≤ 25s for 1,249 targets)**.

---

## 1. Why Previous Approaches Hit Ceilings

| Approach | Strength | Fundamental Limit |
| :--- | :--- | :--- |
| **Modes 0–3 (`PipelineLayout.cpp`)** | Fast (~17s), deterministic, readable | 1D horizontal bus stretches wide (`~308×50`), no aspect-ratio optimization, mixes belt tiers |
| **Mode 4 (`SynthLayout.cpp`)** | Tight 2D area (`15.8M` on `--realistic`) | SA + multi-pass A* takes ~483s, produces non-tileable spaghetti, relies on belt weaving |
| **Mode 5 Phase A–C prototype** | Single belt tier, `OUT:` labels, fast (19s) | Still delegates to 1D `generateLayout()`; naive shelf packer lacked perimeter pin contracts and exact channel widths |

Mode 5 solves this by separating layout synthesis into **six exact, deterministic stages**, each with a well-defined mathematical formulation.

---

## 2. Pipeline Overview

```mermaid
flowchart TD
    S0["Production Plan DAG G = (V, E)"] --> S1["Stage 1: Exact Throughput & Inserter Sizing\n(Integer capacity + headroom constraints)"]
    S1 --> S2["Stage 2: Direct-Insertion Motif Matching\n(Max-weight matching on small-ratio pairs)"]
    S2 --> S3["Stage 3: Parametric Macro Synthesis\n(Perimeter pin contracts + Pareto shape curves)"]
    S3 --> S4["Stage 4: Topological Floorplanning\n(Sugiyama crossing min + Stockmeyer DP)"]
    S4 --> S5["Stage 5: Exact Channel Routing\n(Left-Edge track packing + orthogonal crossings)"]
    S5 --> S6["Stage 6: Pole Alignment, OUT Labels & Load Check\n(overlaps = 0, unreached = 0, load ≤ 100%)"]
```

---

## 3. Stage 1 — Exact Throughput & Inserter-Feasible Sizing

For each production stage $s \in V$ with recipe $r_s$, machine $m_s$ (footprint $w_s \times h_s$, crafting speed $v_s$, fluid ports $p_s^L, p_s^R$ on West/East edges), target output rate $R_s$, and belt capacity $B$:

### 3.1 Effective Machine & Inserter Rates
- **Per-machine craft output:**
  $$r_{\text{craft}}(s) = \frac{v_s \cdot \text{yield}(r_s, s)}{\text{time}(r_s)} \cdot (1 + \text{prod}_s)$$
- **Effective inserter throughput** for tier $t$ and research level $\ell \in \{0..7\}$:
  $$\mu_{\text{eff}}(t, \ell, \text{src}) = \eta(\text{src}) \cdot \mu_{\text{probe}}(t, \ell)$$
  where $\mu_{\text{probe}}(t, \ell)$ is the measured swing rate (`tools/ingame_inserter_probe.py`) and $\eta(\text{src})$ accounts for moving-belt pickup overhead ($\eta \approx 0.90$ from belt, $1.00$ direct machine-to-machine).

### 3.2 Integer Sizing Problem
Find the minimum integer machine count $N_s \in \mathbb{Z}^+$ satisfying all three physical invariants simultaneously:

1. **Duty-cycle headroom** (prevents the `1.00`-duty-cycle backpressure oscillation that dropped RCU `0.5/s` from 100% to 89%):
   $$\frac{R_s}{N_s \cdot r_{\text{craft}}(s)} \le \rho_{\max}, \qquad \rho_{\max} = 0.96$$
2. **Per-side inserter slot feasibility** ($S_L = h_s - p_s^L$, $S_R = h_s - p_s^R$):
   $$\sum_{i \in G_L(s)} \left\lceil \frac{q_{s,i} / N_s}{\mu_{\text{eff}}(t_i, \ell, \text{belt})} \right\rceil \le S_L, \qquad \sum_{j \in G_R(s)} \left\lceil \frac{q_{s,j} / N_s}{\mu_{\text{eff}}(t_j, \ell, \text{belt})} \right\rceil \le S_R$$
   where $t_i$ uses $\min(\mu_{\text{normal}}, \mu_{\text{long}})$ whenever a feed may land on a near-side yellow inserter.
3. **Belt & lane capacity splitting:**
   Split stage $s$ into $K_s$ identical parallel sub-strips so no belt or shared half-belt saturates:
   $$K_s = \max\!\left(1,\; \left\lceil \frac{\max_{k \in \text{full}} q_{s,k}}{0.95 \, B} \right\rceil,\; \left\lceil \frac{\max_{k \in \text{half}} q_{s,k}}{0.475 \, B} \right\rceil\right)$$

### 3.3 Single-Tier Belt Selection
Let $q_{\max} = \max_{s, k \text{ solid}} q_{s,k}$ be the peak single-strip solid flow. Pick the unique belt tier:
$$b^* = \arg\min_{b \in \mathcal{B}(\text{surface})} \left\{ \text{speed}(b) \;\middle|\; \text{speed}(b) \ge \max(\text{speed}(b_{\text{default}}), q_{\max}) \;\land\; \text{speed}(b) \le \text{speed}(b_{\max}) \right\}$$
Every belt, underground belt, and splitter in the blueprint uses $b^*$ so a single upgrade planner upgrades the entire factory.

---

## 4. Stage 2 — Direct-Insertion Motif Extraction

Given the solid subgraph of $G = (V, E)$, a producer-consumer pair $(u \to v)$ is eligible for a **direct-insertion cell** if:
- $u$ feeds only $v$ (or a dedicated partition of $N_u$ machines feeds $v$),
- both $u$ and $v$ are solid-coupled on edge $(u, v)$, and
- there exist small integers $a, b \in \{1, 2, 3, 4\}$ with low ratio waste:
  $$\varepsilon(a, b) = \frac{\max(a / N_u^*,\; b / N_v^*)}{\min(a / N_u^*,\; b / N_v^*)} - 1 \le 0.15$$

Assign each candidate edge $(u, v)$ a net benefit score:
$$W(u, v) = \alpha_f \cdot f(u, v) + \alpha_i \cdot \Delta\text{inserters}(u, v) - \alpha_w \cdot \varepsilon(a, b) - \alpha_a \cdot \Delta\text{area}(u, v)$$

Solve **Maximum-Weight Matching** on the eligible edges (exact tree DP or greedy + 2-opt on general DAGs, $O(|V|^2)$) to select disjoint direct-insertion motifs (e.g., `3 copper-cable : 2 electronic-circuit`). Unmatched stages remain standalone modules.

---

## 5. Stage 3 — Parametric Macro Synthesis & Pin Contracts

This stage fixes the port-collision problem of the naive shelf packer: **every module $M_k$ is a sealed rectangular macro** $[0, W_k) \times [0, H_k)$ with a strict boundary pin contract.

### 5.1 Boundary Pin Contract
- **No internal entity** may lie outside $[0, W_k) \times [0, H_k)$.
- **Inputs** terminate strictly on the **West boundary** ($x = 0$, belt facing East) with a guaranteed clear stub at $x = -1$.
- **Outputs** terminate strictly on the **East boundary** ($x = W_k - 1$, belt facing East) with a guaranteed clear stub at $x = W_k$.
- **Fluid manifolds** run strictly East–West along the top/bottom of the macro; machines are rotated and mirrored (`fluid-ports.json`) so identical fluids align on one straight pipe manifold with West/East boundary stubs.
- **Beacon compatibility:** when `settings.useBeacons` is enabled, each macro reserves a 3-tile beacon strip along its outer North/South seam so adjacent stacked macros **share beacons**.

### 5.2 Pareto Shape Curves (Aspect-Ratio Freedom)
For a module $M_k$ with $N_k$ machines (or $C_k$ direct-insertion cells), instead of emitting one fixed tall column, synthesize its **discrete Pareto shape curve**:
$$\mathcal{S}_k = \left\{ \left(W_k^{(c)},\, H_k^{(c)}\right) \;\middle|\; c \in \{1, 2, \dots, c_{\max}\} \text{ columns} \right\}$$
pruning any dominated point where $W' \ge W$ and $H' \ge H$. Typically $|\mathcal{S}_k| \in [1, 4]$.

### 5.3 Electric Pole Pitch Quantization
Let $P$ be the supply width of the selected pole from `fluid-ports.json` (`poles`). Module heights $H_k$ and row pitches are padded by at most 1–2 tiles when close to a multiple of $P$, ensuring two stamped copies share power coverage cleanly.

---

## 6. Stage 4 — Topological Floorplanning (Sugiyama + Stockmeyer DP)

### 6.1 Layer Assignment (West → East Flow)
Assign each module $M_k$ to a logical layer $L(k) \in \{0, 1, \dots, D\}$ via longest-path topological layering:
$$L(k) = \begin{cases} 0 & \text{if } \text{in-deg}(M_k) = 0 \\ 1 + \max_{(u, k) \in E} L(u) & \text{otherwise} \end{cases}$$
Long-span edges skipping $L(v) - L(u) > 1$ insert lightweight **pass-through feed tracks** in intermediate layers so routing stays strictly local between adjacent layers.

### 6.2 Crossing Minimization (Barycenter Heuristic)
Within each layer $\mathcal{L}_\ell$, order modules vertically by the flow-weighted barycenter of their neighbors in $\mathcal{L}_{\ell-1}$ (forward sweep) and $\mathcal{L}_{\ell+1}$ (backward sweep), iterating 4 sweeps:
$$\text{bary}(k) = \frac{\sum_{u \in N(k)} f(u, k) \cdot y(u)}{\sum_{u \in N(k)} f(u, k)}$$
Runs in $O(|E|)$ per sweep and eliminates almost all visual belt crossings.

### 6.3 Exact Area & Aspect-Ratio Optimization (Stockmeyer's Algorithm)
Represent the layered layout as a **slicing tree** $T$:
- Vertical cuts (`V`) separate adjacent layers $\mathcal{L}_0 \mid \mathcal{L}_1 \mid \dots \mid \mathcal{L}_D$.
- Horizontal cuts (`H`) stack modules inside each layer $\mathcal{L}_\ell$.

At each internal node of $T$, combine the sorted Pareto shape curves of its two children in $O(|\mathcal{S}_L| + |\mathcal{S}_R|)$:
- **Horizontal cut (`H`):** $(W, H) = (\max(W_L, W_R),\; H_L + H_R + g_H)$
- **Vertical cut (`V`):** $(W, H) = (W_L + W_R + C_{\text{chan}},\; \max(H_L, H_R))$

At the root of $T$, pick the exact optimal $(W^*, H^*) \in \mathcal{S}_{\text{root}}$ minimizing:
$$\mathcal{J}(W, H) = W \cdot H + \lambda_{\text{ar}} \cdot (W \cdot H) \cdot \max\!\left(0,\; \frac{W}{H} - 2.0,\; \frac{H}{W} - 2.0\right)^2$$
and back-trace top-down to select each module's optimal column count $c_k^*$ and exact coordinates $(x_k, y_k)$.

**Complexity:** $O(|V| \cdot |\mathcal{S}_{\max}|) < 1\text{ ms}$ per blueprint — deterministic, zero randomness, zero SA stalls.

---

## 7. Stage 5 — Exact Channel Routing (Left-Edge Algorithm)

Between every adjacent pair of layers $\mathcal{L}_\ell$ and $\mathcal{L}_{\ell+1}$, we have a dedicated vertical routing channel with pins strictly on its West wall (exports of $\mathcal{L}_\ell$) and East wall (imports of $\mathcal{L}_{\ell+1}$).

### 7.1 Track Assignment (Hashimoto–Stevens Left-Edge Algorithm)
Each net $e$ connecting pin(s) in $\mathcal{L}_\ell$ to pin(s) in $\mathcal{L}_{\ell+1}$ spans the vertical interval:
$$I(e) = \left[y_{\min}(e),\; y_{\max}(e)\right]$$
1. Sort nets by $y_{\min}(e)$ ascending.
2. Greedily pack non-overlapping intervals into vertical tracks $t = 0, 1, \dots, T-1$ (keeping 1-tile clearance between fluid pipes of different fluid types).
3. **Exact channel width:**
   $$C_\ell = 2 + \sum_{t=0}^{T-1} w(t)$$
   where $w(t) = 1$ for solid belt tracks and $w(t) = 2$ for fluid pipe tracks (1 pipe + 1 isolation tile).
   By the Left-Edge theorem, when there are no vertical constraint cycles, $T$ equals the **exact theoretical minimum** (channel density $\max_y |\{e : y \in I(e)\}|$).

### 7.2 Clean Orthogonal Crossings & Fan-Out
- **Horizontal stubs** leave West pins moving East to their assigned track $x_t$, turn North/South along track $x_t$, and turn East into their East pin(s).
- **Perpendicular crossings:** when a horizontal stub crosses another net's vertical track $x_{t'}$, it hops cleanly underneath with a single-tier underground belt (or `pipe-to-ground`) — **never** weaving two parallel belts in the same row.
- **Multi-consumer fan-out:** when net $e$ has $m \ge 2$ East pins on track $x_t$, insert `1×2` splitters directly on track $x_t$ at each branch point (costing 1 extra tile of track width only for fan-out nets) instead of running $m$ parallel trunks.
- **Fluid extent guard:** if any connected pipe network's bounding box exceeds 320 tiles on either axis, insert a pump via `DataProcessor::selectPumpForRate()` on a straight channel segment.

### 7.3 Perimeter I/O Discipline
- **Raw inputs** on layer 0 enter cleanly along the **West** (or **South**) perimeter with labeled `display-panel` markers.
- **Final products** on layer $D$ exit cleanly along the **East** perimeter with `OUT: <item> <rate>/s` `display-panel` labels.

---

## 8. Stage 6 — Verification & Quality Metrics

Every Mode 5 blueprint passes the same strict acceptance checks as Mode 4:
1. `overlaps == 0`
2. `analyzeLoad(info, stages, *this).unreached.empty()`
3. `maxBeltLoad <= 1.0` (0 slow belts)
4. Fallback to Mode 2 only if a degenerate cycle or unpipable multi-fluid recipe violates (1)–(3), stamped clearly in `layoutBadge`.

### Benchmark Targets (vs. Current Baselines)
| Metric | Mode 2 | Mode 4 | Mode 5 (Current) | Mode 5 (Target) |
| :--- | :---: | :---: | :---: | :---: |
| `--realistic` ok / FAIL | `921 / 0` | `921 / 0` | `921 / 0` | **`921 / 0`** |
| `--realistic` area | `18.6M` | `15.8M` | `23.3M` | **≤ `17.5M`** |
| `--realistic` runtime | `17s` | `483s` | `20s` | **≤ `25s`** |
| `RCU 0.5/s` in-game | — | `73%` | `89%` | **≥ `98%`** |
| Single belt tier | No | No | Yes | **Yes** |
| Tileable / readable | Partial | No | Partial | **Yes** |

---

## 9. Implementation Roadmap

| Milestone | Scope | Verification Gate |
| :--- | :--- | :--- |
| **M1: Exact Sizing + Sealed Macro Builder** | Add $\rho_{\max} = 0.96$ headroom + Pareto shape curve $\mathcal{S}_k$ + strict West/East boundary pin stubs (solid & fluid) | `item-rocket-control-unit@0.5` hits **≥ 98%** in-game; every macro passes pin-contract unit check |
| **M2: Sugiyama + Stockmeyer Floorplanner** | Layering, 4-sweep barycenter ordering, exact Stockmeyer shape-curve DP | `item-inserter`, `item-assembling-machine-1`, `item-electric-furnace` pack to aspect ratio ≤ `2.0` in `< 5 ms` |
| **M3: Left-Edge Channel Router** | Exact interval track packing, orthogonal single-tier underground crossings, inline 1×2 splitter fan-out, fluid pipe tracks + 320-tile pump split | `--quick --modes 5`: `15/15 ok, 0 FAIL, 0 slow belts`, **0 fallbacks** |
| **M4: Direct-Insertion Motif Matching + Full Sweep** | Max-weight matching for small-ratio solid pairs, pole-pitch quantization, `--realistic --modes 5` + space/vanilla checks | `921/921 ok, 0 FAIL`, area **≤ `17.5M`**, runtime **≤ `25s`** |
