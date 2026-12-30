"""Select numactl arguments for one PGO training run without waiting for free CPUs."""

import os
import random
import sys
from pathlib import Path

import psutil

# Match the affinity limit and reservation name used by XiangShan's get_free_cores.
MAX_BOUND_CPUS = 16
RESERVATION_NAME = "get-free-cores-reservation"
ACTIVE = (psutil.STATUS_RUNNING, psutil.STATUS_DISK_SLEEP, psutil.STATUS_WAKING, psutil.STATUS_WAITING)


def bound_cpus(threads):
    busy = set()
    limit = max(MAX_BOUND_CPUS, threads)
    for proc in psutil.process_iter(["cpu_affinity", "status", "name"]):
        cpus = set(proc.info["cpu_affinity"] or ())
        if proc.pid == os.getpid() or not cpus or len(cpus) > limit:
            continue
        try:
            status = proc.info["status"]
            active = status in ACTIVE or (
                proc.info["name"] == "sleep" and proc.cmdline()[:1] == [RESERVATION_NAME]
            )
            if not active and status != psutil.STATUS_SLEEPING:
                continue

            for thread in proc.threads():
                if thread.id == proc.pid:
                    continue
                try:
                    cpus.update(os.sched_getaffinity(thread.id))
                    if not active:
                        active = psutil.Process(thread.id).status() in ACTIVE
                except (ProcessLookupError, PermissionError, psutil.NoSuchProcess, psutil.AccessDenied):
                    continue

            if active and len(cpus) <= limit:
                busy.update(cpus)
        except (psutil.NoSuchProcess, psutil.AccessDenied):
            continue
    return busy


def select_cpus(threads):
    allowed = os.sched_getaffinity(0)
    if threads < 1 or threads > len(allowed):
        return

    load = psutil.cpu_percent(interval=0.1, percpu=True)
    busy = bound_cpus(threads)
    candidates = []
    for node in Path("/sys/devices/system/node").glob("node[0-9]*"):
        # Account for activity on both SMT siblings, even outside our cpuset.
        cores = {}
        for path in node.glob("cpu[0-9]*"):
            siblings = (path / "topology/thread_siblings_list").read_text()
            cores.setdefault(siblings, set()).add(int(path.name[3:]))

        available = {}
        for core in cores.values():
            usable = core & allowed
            usage = sum(load[cpu] for cpu in core)
            if usable and core.isdisjoint(busy) and usage < 100:
                available[min(usable)] = usage

        # Prefer light cores, but keep binding when a node needs busier cores to fill the group.
        light = [cpu for cpu, usage in available.items() if usage < 50]
        contended = len(light) < threads
        cpus = sorted(available if contended else light)

        # Prefer aligned groups for cache locality. Allow gaps in restricted cpusets.
        for i in range(len(cpus) - threads + 1):
            group = cpus[i:i + threads]
            aligned = group[0] % threads == 0 and group[-1] == group[0] + threads - 1
            usage = sum(available[cpu] for cpu in group)
            # Break ties randomly to spread concurrent PGO jobs.
            score = (contended, not aligned, usage, random.random())
            candidates.append((score, node.name[4:], group))

    if candidates:
        _, node, cpus = min(candidates)
        return node, cpus


if __name__ == "__main__":
    selection = select_cpus(int(sys.argv[1]))
    if selection:
        node, cpus = selection
        print(f"--preferred={node}", "-C", ",".join(map(str, cpus)))
