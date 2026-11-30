# Plot throughput vs packet loss rate from results.csv, and outputs throughput_vs_loss.png
import csv, collections, statistics
import matplotlib
matplotlib.use("Agg")
import matplotlib.pyplot as plt

rows = [r for r in csv.DictReader(open("results.csv")) if r["correct"] == "yes"]
by = collections.defaultdict(list)
for r in rows:
    by[float(r["loss_cfg"])].append((float(r["mbps"]), float(r["measured_loss_pct"])))
xs = sorted(by)
mean = [statistics.mean(v[0] for v in by[x]) for x in xs]
sd = [statistics.pstdev(v[0] for v in by[x]) for x in xs]
plt.figure(figsize=(7, 4.5))
plt.errorbar(xs, mean, yerr=sd, marker="o", capsize=4)
plt.xlabel("Packet loss rate (%)")
plt.ylabel("BLAST throughput (Mbps)")
plt.title("BLAST throughput vs packet loss rate")
plt.grid(True, alpha=0.3)
plt.tight_layout()
plt.savefig("throughput_vs_loss.png", dpi=200)
print("loss%, mean Mbps, sd, measured loss%")
for x in xs:
    print(x, round(statistics.mean(v[0] for v in by[x]), 2), round(statistics.pstdev(v[0] for v in by[x]), 2), round(statistics.mean(v[1] for v in by[x]), 2))
