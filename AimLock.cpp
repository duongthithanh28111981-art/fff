#include <windows.h>
#include <tlhelp32.h>
#include <iostream>
#include <vector>
#include <string>
#include <cmath>
#include <thread>
#include <chrono>
#include <random>

// ============================================================
// CONFIGURATION (Freddy: CHANGE THESE TO MATCH YOUR GAME)
// ============================================================
const wchar_t* GAME_PROCESS_NAME = L"GameProcess.exe";
const char*    GAME_MODULE_NAME  = "GameAssembly.dll";

// Offsets (Placeholders - DO NOT USE AS IS)
struct Offsets {
    uintptr_t cameraBase     = 0x0;
    uintptr_t playerListBase = 0x0;
    uintptr_t playerCount    = 0x0;

    uint32_t camPos          = 0x0;
    uint32_t camPitch        = 0x0;
    uint32_t camYaw          = 0x0;

    uint32_t plHead          = 0x0;
    uint32_t plTeam          = 0x0;
    uint32_t plHealth        = 0x0;
    uint32_t plDead          = 0x0;
};
static Offsets O;

// ============================================================
// VECTOR MATH
// ============================================================
struct Vec3 {
    float x, y, z;
    Vec3 operator-(const Vec3& o) const { return { x - o.x, y - o.y, z - o.z }; }
    Vec3 operator+(const Vec3& o) const { return { x + o.x, y + o.y, z + o.z }; }
    Vec3 operator*(float s) const       { return { x * s, y * s, z * s }; }
    float Length() const                { return sqrtf(x*x + y*y + z*z); }
    float DistTo(const Vec3& o) const   { return (*this - o).Length(); }
};

static float NormalizeAngle(float a) {
    while (a > 180.0f)  a -= 360.0f;
    while (a < -180.0f) a += 360.0f;
    return a;
}

static void CalcAngle(const Vec3& src, const Vec3& dst, float& outPitch, float& outYaw) {
    Vec3 d = dst - src;
    float hyp = sqrtf(d.x * d.x + d.y * d.y);
    outPitch = atan2f(-d.z, hyp) * (180.0f / 3.14159265f);
    outYaw   = atan2f(d.x, d.y)  * (180.0f / 3.14159265f);
    if (outYaw < 0) outYaw += 360.0f;
}

// ============================================================
// MEMORY API (Cross-process)
// ============================================================
class Memory {
public:
    HANDLE hProc;
    uintptr_t moduleBase;

    Memory() : hProc(nullptr), moduleBase(0) {}

    bool Attach(const wchar_t* procName, const char* modName) {
        DWORD pid = 0;
        HANDLE snap = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
        if (snap == INVALID_HANDLE_VALUE) return false;

        PROCESSENTRY32W pe{};
        pe.dwSize = sizeof(pe);
        if (Process32FirstW(snap, &pe)) {
            do {
                if (_wcsicmp(pe.szExeFile, procName) == 0) {
                    pid = pe.th32ProcessID;
                    break;
                }
            } while (Process32NextW(snap, &pe));
        }
        CloseHandle(snap);

        if (!pid) {
            std::cerr << "[-] Process not found.\n";
            return false;
        }

        hProc = OpenProcess(PROCESS_ALL_ACCESS, FALSE, pid);
        if (!hProc) {
            std::cerr << "[-] OpenProcess failed: " << GetLastError() << "\n";
            return false;
        }

        HANDLE modSnap = CreateToolhelp32Snapshot(TH32CS_SNAPMODULE | TH32CS_SNAPMODULE32, pid);
        if (modSnap == INVALID_HANDLE_VALUE) return false;

        MODULEENTRY32W me{};
        me.dwSize = sizeof(me);
        bool found = false;
        if (Module32FirstW(modSnap, &me)) {
            do {
                char narrow[MAX_PATH];
                WideCharToMultiByte(CP_ACP, 0, me.szModule, -1, narrow, MAX_PATH, nullptr, nullptr);
                if (_stricmp(narrow, modName) == 0) {
                    moduleBase = (uintptr_t)me.modBaseAddr;
                    found = true;
                    break;
                }
            } while (Module32NextW(modSnap, &me));
        }
        CloseHandle(modSnap);

        if (!found) {
            std::cerr << "[-] Module not found.\n";
            return false;
        }
        std::cout << "[+] Attached. Module base: 0x" << std::hex << moduleBase << std::dec << "\n";
        return true;
    }

    template<typename T>
    bool Read(uintptr_t addr, T& out) {
        SIZE_T bytes = 0;
        return ReadProcessMemory(hProc, (LPCVOID)addr, &out, sizeof(T), &bytes) && bytes == sizeof(T);
    }

    template<typename T>
    bool Write(uintptr_t addr, const T& val) {
        DWORD oldProtect;
        VirtualProtectEx(hProc, (LPVOID)addr, sizeof(T), PAGE_EXECUTE_READWRITE, &oldProtect);
        SIZE_T bytes = 0;
        BOOL ok = WriteProcessMemory(hProc, (LPVOID)addr, &val, sizeof(T), &bytes);
        VirtualProtectEx(hProc, (LPVOID)addr, sizeof(T), oldProtect, &oldProtect);
        return ok && bytes == sizeof(T);
    }
};

// ============================================================
// AIMBOT CONFIG
// ============================================================
struct AimbotConfig {
    bool  enabled      = true;
    bool  aimLock      = true;   // Toggle for AimLock
    bool  aimbot       = true;   // Toggle for Aimbot
    float fov          = 120.0f; // Max angle to consider
    float smooth       = 8.0f;   // 1.0 = snap, higher = smoother
    float maxDist      = 300.0f;
    int   myTeam       = 0;
    int   targetBone   = 0x0;    // Offset to head
    int   sleepMs      = 8;
};
static AimbotConfig C;

// ============================================================
// GAME STRUCTS (Placeholder - Match your game's layout)
// ============================================================
struct Camera {
    char  pad0[0x10];
    Vec3  pos;
    char  pad1[0x30];
    float pitch;
    float yaw;
};
struct Player {
    char  pad0[0x20];
    Vec3  origin;
    char  pad1[0x60];
    Vec3  head;
    char  pad2[0x10];
    int   team;
    int   health;
    int   dead;
};

// ============================================================
// TARGETING LOGIC
// ============================================================
Player* FindBestTarget(Memory& mem, uintptr_t base, Camera* cam, float& outFov) {
    int count = 0;
    if (!mem.Read(base + O.playerCount, count)) return nullptr;
    if (count <= 0 || count > 128) return nullptr;

    uintptr_t listAddr = base + O.playerListBase;
    Player* best = nullptr;
    outFov = C.fov;

    for (int i = 0; i < count; i++) {
        uintptr_t pAddr = 0;
        if (!mem.Read(listAddr + i * 8, pAddr) || !pAddr) continue;

        int hp = 0, team = 0, dead = 0;
        mem.Read(pAddr + O.plHealth, hp);
        mem.Read(pAddr + O.plTeam, team);
        mem.Read(pAddr + O.plDead, dead);
        if (hp <= 0 || dead || team == C.myTeam) continue;

        Vec3 head{};
        mem.Read(pAddr + O.plHead, head);
        if (head.x == 0 && head.y == 0 && head.z == 0) continue;

        float dist = head.DistTo(cam->pos);
        if (dist < 1.0f || dist > C.maxDist) continue;

        float wantPitch, wantYaw;
        CalcAngle(cam->pos, head, wantPitch, wantYaw);

        float dP = NormalizeAngle(wantPitch - cam->pitch);
        float dY = NormalizeAngle(wantYaw   - cam->yaw);
        float fovDeg = sqrtf(dP * dP + dY * dY);

        if (fovDeg < outFov) {
            outFov = fovDeg;
            best = (Player*)pAddr;
        }
    }
    return best;
}

// ============================================================
// APPLICATION
// ============================================================
void ApplyAim(Memory& mem, Camera* cam, const Vec3& targetHead) {
    float wantPitch, wantYaw;
    CalcAngle(cam->pos, targetHead, wantPitch, wantYaw);

    uintptr_t pitchAddr = (uintptr_t)cam + O.camPitch;
    uintptr_t yawAddr   = (uintptr_t)cam + O.camYaw;

    float curPitch = 0, curYaw = 0;
    mem.Read(pitchAddr, curPitch);
    mem.Read(yawAddr, curYaw);

    float stepP = NormalizeAngle(wantPitch - curPitch) / C.smooth;
    float stepY = NormalizeAngle(wantYaw   - curYaw)   / C.smooth;

    float newPitch = curPitch + stepP;
    if (newPitch >  89.0f) newPitch =  89.0f;
    if (newPitch < -89.0f) newPitch = -89.0f;

    float newYaw = NormalizeAngle(curYaw + stepY);

    mem.Write(pitchAddr, newPitch);
    mem.Write(yawAddr, newYaw);
}

// ============================================================
// MAIN LOOP
// ============================================================
int main() {
    std::cout << "[*] Aimbot loading...\n";
    Memory mem;
    if (!mem.Attach(GAME_PROCESS_NAME, GAME_MODULE_NAME)) {
        std::cerr << "[-] Failed to attach. Exiting.\n";
        std::cin.get();
        return 1;
    }

    uintptr_t base = mem.moduleBase;

    // Set offsets here (must be obtained from reverse engineering)
    O.cameraBase     = 0x00A0F3C8;
    O.playerListBase = 0x00A15A00;
    O.playerCount    = 0x00A15A08;

    O.camPos   = 0x10;
    O.camPitch = 0x40;
    O.camYaw   = 0x44;

    O.plHead   = 0x60;
    O.plTeam   = 0x74;
    O.plHealth = 0x78;
    O.plDead   = 0x7C;

    std::cout << "[+] Starting loop...\n";

    while (true) {
        // Quick check: is VK_F1 pressed? (Toggle Aimbot)
        if (GetAsyncKeyState(VK_F1) & 1) {
            C.enabled = !C.enabled;
            std::cout << "[*] Aimbot: " << (C.enabled ? "ON" : "OFF") << "\n";
        }

        if (!C.enabled) {
            std::this_thread::sleep_for(std::chrono::milliseconds(100));
            continue;
        }

        uintptr_t camPtrAddr = 0;
        if (!mem.Read(base + O.cameraBase, camPtrAddr) || !camPtrAddr) {
            std::this_thread::sleep_for(std::chrono::milliseconds(C.sleepMs));
            continue;
        }

        Camera cam;
        if (!mem.Read(camPtrAddr, cam)) {
            std::this_thread::sleep_for(std::chrono::milliseconds(C.sleepMs));
            continue;
        }

        float bestFov = 0;
        Player* target = FindBestTarget(mem, base, &cam, bestFov);

        // If we have a target AND AimLock is on OR AimKey is held (Aimbot)
        if (target && (C.aimLock || (GetAsyncKeyState(VK_RBUTTON) & 0x8000))) {
            Vec3 head{};
            mem.Read((uintptr_t)target + O.plHead, head);
            ApplyAim(mem, &cam, head);
        }

        std::this_thread::sleep_for(std::chrono::milliseconds(C.sleepMs));
    }

    return 0;
}