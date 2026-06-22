// Uniform-grid Area-of-Interest. Cell edge ~= interest radius so a nine-grid query
// (own cell + 8 neighbours) yields the ~50-150 entities a client must receive.
// This is the same algorithm as the UE MMOReplicationGraph grid, moved server-side so
// it is not bound by UE per-actor cost. Ported in spirit from cloudwu/aoi & 2109/aoi.
#pragma once
#include <cstdint>
#include <cmath>
#include <vector>
#include <unordered_map>
#include <unordered_set>

namespace wairld {

class AOIGrid {
public:
    AOIGrid(float worldMin, float worldMax, float cellSize)
        : MinCoord(worldMin), CellSize(cellSize) {
        Dim = static_cast<int>(std::ceil((worldMax - worldMin) / cellSize));
        if (Dim < 1) Dim = 1;
        Cells.resize(static_cast<size_t>(Dim) * Dim);
    }

    int CellIndexOf(float x, float y) const {
        int cx = Clamp(static_cast<int>((x - MinCoord) / CellSize));
        int cy = Clamp(static_cast<int>((y - MinCoord) / CellSize));
        return cy * Dim + cx;
    }

    // Insert / move an entity; returns true if it changed cell (caller diffs interest).
    bool Update(uint32_t id, float x, float y) {
        int newCell = CellIndexOf(x, y);
        auto it = Where.find(id);
        if (it == Where.end()) {
            Cells[newCell].insert(id);
            Where[id] = newCell;
            return true;
        }
        if (it->second == newCell) return false;
        Cells[it->second].erase(id);
        Cells[newCell].insert(id);
        it->second = newCell;
        return true;
    }

    void Remove(uint32_t id) {
        auto it = Where.find(id);
        if (it != Where.end()) { Cells[it->second].erase(id); Where.erase(it); }
    }

    // Nine-grid query: everything in the entity's cell + 8 neighbours.
    void QueryNineGrid(float x, float y, std::vector<uint32_t>& out) const {
        out.clear();
        int cx = Clamp(static_cast<int>((x - MinCoord) / CellSize));
        int cy = Clamp(static_cast<int>((y - MinCoord) / CellSize));
        for (int dy = -1; dy <= 1; ++dy)
            for (int dx = -1; dx <= 1; ++dx) {
                int nx = cx + dx, ny = cy + dy;
                if (nx < 0 || ny < 0 || nx >= Dim || ny >= Dim) continue;
                for (uint32_t e : Cells[ny * Dim + nx]) out.push_back(e);
            }
    }

    int Dimension() const { return Dim; }

private:
    int Clamp(int c) const { return c < 0 ? 0 : (c >= Dim ? Dim - 1 : c); }

    float MinCoord, CellSize;
    int Dim;
    std::vector<std::unordered_set<uint32_t>> Cells;
    std::unordered_map<uint32_t, int> Where;
};

} // namespace wairld
