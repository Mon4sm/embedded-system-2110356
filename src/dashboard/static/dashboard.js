const byId = (id) => document.getElementById(id);
const clock = new Intl.DateTimeFormat(undefined, { dateStyle: "short", timeStyle: "medium" });
const chartClock = new Intl.DateTimeFormat(undefined, { hour: "2-digit", minute: "2-digit" });
const palette = ["#aaaef1", "#fcb092", "#9bcca9", "#92cde3", "#efd38f", "#d7afe4"];
const canvas = byId("temperature-chart");
const dialog = byId("rename-dialog");
const overrideDialog = byId("override-dialog");

let fleet = [];
let selected = null;
let history = null;
let historyRequest = 0;
let renameTarget = null;
let overrideTarget = null;
let summaryPending = false;
let summaryGeneration = 0;

function number(value, digits, unit = "") {
    return value == null ? "-" : `${value.toFixed(digits)}${unit}`;
}

function date(value) {
    return value ? clock.format(new Date(value)) : "—";
}

function isReporting(cluster) {
    return cluster.alive === true;
}

function setStatus(element, status) {
    element.textContent = status;
    element.className = `status-${status.toLowerCase()}`;
    return element;
}

function conditions(cluster) {
    if (!cluster.received_at) return ["No gateway telemetry yet."];
    if (!isReporting(cluster)) return ["Gateway telemetry stopped arriving."];
    return cluster.nodes.flatMap((node) => {
        if (node.alive === false) return [`${node.name} is offline.`];
        if (node.rpm === 0 && node.duty_cycle_percent > 0) {
            return [`${node.name} reported 0 RPM at ${node.duty_cycle_percent}% duty. Check the fan and tach signal.`];
        }
        return [];
    });
}

function renderFleet() {
    byId("cluster-total").textContent = fleet.length;
    byId("node-total").textContent = fleet.reduce((total, cluster) => total + cluster.nodes.length, 0);
    byId("active-total").textContent = fleet.filter(isReporting).length;
    byId("alert-total").textContent = fleet.reduce((total, cluster) => total + conditions(cluster).length, 0);
    byId("cluster-empty").hidden = fleet.length > 0;
    const nav = byId("clusters");
    const focusedId = nav.contains(document.activeElement) ? document.activeElement.dataset.clusterId : null;
    const buttons = fleet.map((cluster) => {
        const button = document.createElement("button");
        button.type = "button";
        const status = setStatus(document.createElement("span"), isReporting(cluster) ? "Alive" : "Offline");
        button.append(`[${cluster.name}] · `, status);
        button.dataset.clusterId = cluster.cluster_id;
        if (cluster.cluster_id === selected) button.setAttribute("aria-current", "true");
        button.addEventListener("click", () => selectCluster(cluster.cluster_id));
        return button;
    });
    nav.replaceChildren(...buttons);
    if (focusedId) buttons.find((button) => button.dataset.clusterId === focusedId)?.focus({ preventScroll: true });
}

function renderCluster() {
    const cluster = fleet.find((item) => item.cluster_id === selected);
    byId("cluster-detail").hidden = !cluster;
    byId("empty-detail").hidden = Boolean(cluster);
    if (!cluster) return;

    byId("cluster-name").textContent = cluster.name;
    const reporting = isReporting(cluster);
    const live = (value, digits, unit) => number(reporting ? value : null, digits, unit);
    const status = setStatus(document.createElement("span"), reporting ? "Alive" : "Offline");
    byId("cluster-meta").replaceChildren(
        `ID ${cluster.cluster_id} · `, status, ` · Last received ${date(cluster.received_at)}`);
    byId("room-temperature").textContent = live(cluster.room_temperature_c, 1, " °C");
    byId("humidity").textContent = live(cluster.humidity, 1, " %");
    byId("voltage").textContent = live(cluster.voltage, 2, " V");
    byId("rename-cluster").onclick = () => openRename(cluster);
    const focusedNode = byId("nodes").contains(document.activeElement) ? document.activeElement.dataset : null;
    const rows = cluster.nodes.map((node) => {
        const row = document.createElement("tr");
        row.insertCell().textContent = `${node.name} · #${node.node_id}`;
        const nodeStatus = !reporting || node.alive == null ? "Unknown" : node.alive ? "Alive" : "Offline";
        setStatus(row.insertCell(), nodeStatus);
        const values = [live(node.temperature_c, 1), live(node.vibration, 3),
            live(node.rpm, 0), live(node.duty_cycle_percent, 0), date(node.sampled_at)];
        for (const value of values) row.insertCell().textContent = value;
        const button = document.createElement("button");
        button.type = "button";
        button.textContent = "Rename";
        button.setAttribute("aria-label", `Rename ${node.name}`);
        button.dataset.nodeId = node.node_id;
        button.dataset.action = "rename";
        button.addEventListener("click", () => openRename(cluster, node));
        row.insertCell().append(button);
        const control = document.createElement("button");
        control.type = "button";
        control.textContent = node.override_duty == null
            ? "Manual override" : `Requested · ${node.override_duty}%`;
        control.setAttribute("aria-label", `${control.textContent} for ${node.name}`);
        control.dataset.nodeId = node.node_id;
        control.dataset.action = "override";
        control.disabled = node.override_duty == null && (!reporting || node.alive !== true);
        control.addEventListener("click", () => openOverride(cluster, node));
        row.insertCell().append(control);
        return row;
    });
    byId("nodes").replaceChildren(...rows);
    if (focusedNode?.nodeId) Array.from(byId("nodes").querySelectorAll("button"))
        .find((button) => button.dataset.nodeId === focusedNode.nodeId
            && button.dataset.action === focusedNode.action)?.focus({ preventScroll: true });
    byId("node-table").hidden = !rows.length;
    byId("node-empty").hidden = Boolean(rows.length);
    const alerts = conditions(cluster).map((message) => {
        const item = document.createElement("li");
        item.textContent = message;
        return item;
    });
    byId("alerts").replaceChildren(...alerts);
    byId("alerts-empty").hidden = Boolean(alerts.length);
}

function drawChart() {
    if (byId("cluster-detail").hidden) return;
    const box = canvas.getBoundingClientRect();
    const width = box.width;
    const height = box.height;
    const dpr = window.devicePixelRatio || 1;
    canvas.width = width * dpr;
    canvas.height = height * dpr;
    const context = canvas.getContext("2d");
    context.scale(dpr, dpr);
    const legend = byId("chart-legend");
    legend.replaceChildren();
    if (!history?.points.length) return;

    const cluster = fleet.find((item) => item.cluster_id === selected);
    const groups = new Map();
    for (const point of history.points) {
        if (!groups.has(point.node_id)) groups.set(point.node_id, []);
        groups.get(point.node_id).push([Date.parse(point.time), point.temperature]);
    }
    const temperatures = history.points.map((point) => point.temperature);
    const lower = Math.floor(Math.min(...temperatures) - 1);
    const upper = Math.ceil(Math.max(...temperatures) + 1);
    const start = Date.parse(history.start);
    const end = Date.parse(history.end);
    const left = 48;
    const right = width - 18;
    const top = 15;
    const bottom = height - 33;
    if (right <= left) return;
    const x = (time) => left + (time - start) / (end - start) * (right - left);
    const y = (temperature) => bottom - (temperature - lower) / (upper - lower) * (bottom - top);
    context.font = "12px Cozette, monospace";
    context.fillStyle = "#a5aebe";
    context.strokeStyle = "#353945";
    context.textAlign = "right";
    for (let index = 0; index <= 4; index++) {
        const value = lower + (upper - lower) * index / 4;
        const line = y(value);
        context.beginPath();
        context.moveTo(left, line);
        context.lineTo(right, line);
        context.stroke();
        context.fillText(`${value.toFixed(1)}°`, left - 8, line + 4);
    }
    for (let index = 0; index <= 4; index++) {
        const time = start + (end - start) * index / 4;
        context.textAlign = index === 0 ? "left" : index === 4 ? "right" : "center";
        context.fillText(chartClock.format(time), x(time), height - 10);
    }
    // Keep colors stable even if a sensor has no samples in the selected window.
    const nodeOrder = [null, ...cluster.nodes.map((node) => node.node_id)];
    for (const [key, points] of groups) {
        const index = Math.max(0, nodeOrder.indexOf(key));
        const color = palette[index % palette.length];
        const title = key == null ? "Room" : cluster.nodes.find((node) => node.node_id === key)?.name ?? `Node ${key}`;
        const item = document.createElement("li");
        const swatch = document.createElement("canvas");
        swatch.width = swatch.height = 8;
        swatch.setAttribute("aria-hidden", "true");
        const swatchContext = swatch.getContext("2d");
        swatchContext.fillStyle = color;
        swatchContext.fillRect(0, 0, 8, 8);
        item.append(swatch, title);
        legend.append(item);
        context.strokeStyle = color;
        context.fillStyle = color;
        context.lineWidth = 2;
        let lastTime = null;
        context.beginPath();
        for (const [time, temperature] of points) {
            if (lastTime == null || time - lastTime > 1.5 * history.bucket_seconds * 1000) {
                context.moveTo(x(time), y(temperature));
            } else {
                context.lineTo(x(time), y(temperature));
            }
            lastTime = time;
        }
        context.stroke();
        for (const [time, temperature] of points) {
            context.beginPath();
            context.arc(x(time), y(temperature), 2, 0, 2 * Math.PI);
            context.fill();
        }
    }
}

async function loadHistory() {
    if (selected === null) return;
    const request = ++historyRequest;
    const status = byId("history-status");
    try {
        const range = byId("history-range").value;
        const response = await fetch(`/api/clusters/${selected}/history?minutes=${range}`, {
            signal: AbortSignal.timeout(8000),
        });
        if (!response.ok) throw new Error("History unavailable");
        const result = await response.json();
        if (request !== historyRequest) return;
        history = result;
        status.hidden = result.points.length > 0;
        status.textContent = "No temperature readings in this range.";
        drawChart();
    } catch {
        if (request !== historyRequest) return;
        status.hidden = false;
        status.textContent = history ? "Refresh failed. Showing the last loaded history." : "Temperature history unavailable.";
    }
}

function resetHistory() {
    history = null;
    byId("history-status").hidden = false;
    byId("history-status").textContent = "Loading temperatures…";
    drawChart();
    return loadHistory();
}

function selectCluster(id) {
    selected = id;
    renderFleet();
    renderCluster();
    resetHistory();
}

function openRename(cluster, node) {
    const target = node ?? cluster;
    const endpoint = `/api/clusters/${cluster.cluster_id}${node ? `/nodes/${node.node_id}` : ""}`;
    renameTarget = { clusterId: cluster.cluster_id, nodeId: node?.node_id, endpoint };
    byId("rename-title").textContent = node ? "Rename node" : "Rename cluster";
    byId("device-name").value = target.name;
    byId("rename-error").hidden = true;
    dialog.showModal();
    byId("device-name").select();
}

byId("rename-cancel").addEventListener("click", () => dialog.close());
byId("rename-form").addEventListener("submit", async (event) => {
    event.preventDefault();
    const { clusterId, nodeId, endpoint } = renameTarget;
    const save = byId("rename-save");
    const error = byId("rename-error");
    save.disabled = true;
    error.hidden = true;
    try {
        const response = await fetch(endpoint, {
            method: "PATCH",
            headers: { "Content-Type": "application/json" },
            body: JSON.stringify({ name: byId("device-name").value.trim() }),
            signal: AbortSignal.timeout(8000),
        });
        if (!response.ok) throw new Error("Rename failed");
        const { name } = await response.json();
        const cluster = fleet.find((item) => item.cluster_id === clusterId);
        const target = nodeId === undefined ? cluster : cluster?.nodes.find((node) => node.node_id === nodeId);
        if (target) target.name = name;
        summaryGeneration++;
        dialog.close();
        renderFleet();
        renderCluster();
        drawChart();
    } catch {
        error.textContent = "Could not save the name. Enter 1–80 characters and try again.";
        error.hidden = false;
    } finally {
        save.disabled = false;
    }
});

function openOverride(cluster, node) {
    overrideTarget = { clusterId: cluster.cluster_id, nodeId: node.node_id };
    byId("override-node").textContent = node.override_until
        ? `${node.name} · requested until ${date(node.override_until)}` : node.name;
    byId("override-duty").value = node.override_duty ?? node.duty_cycle_percent ?? "";
    byId("override-error").hidden = true;
    byId("override-cancel").hidden = node.override_duty == null;
    byId("override-save").disabled = !isReporting(cluster) || node.alive !== true;
    overrideDialog.showModal();
}

async function updateOverride(dutyCycle) {
    const { clusterId, nodeId } = overrideTarget;
    const save = byId("override-save");
    const cancel = byId("override-cancel");
    const error = byId("override-error");
    const saveWasDisabled = save.disabled;
    save.disabled = cancel.disabled = true;
    error.hidden = true;
    try {
        const response = await fetch(`/api/clusters/${clusterId}/nodes/${nodeId}/override`, {
            method: "PUT",
            headers: { "Content-Type": "application/json" },
            body: JSON.stringify({ duty_cycle: dutyCycle }),
            signal: AbortSignal.timeout(8000),
        });
        if (!response.ok) {
            throw new Error(response.status === 409
                ? "The gateway and node must both be alive." : "Could not update the request. Try again.");
        }
        const result = await response.json();
        const cluster = fleet.find((item) => item.cluster_id === clusterId);
        const node = cluster?.nodes.find((item) => item.node_id === nodeId);
        if (node) Object.assign(node, result);
        summaryGeneration++;
        overrideDialog.close();
        renderCluster();
    } catch (failure) {
        error.textContent = failure.message;
        error.hidden = false;
    } finally {
        save.disabled = saveWasDisabled;
        cancel.disabled = false;
    }
}

byId("override-close").addEventListener("click", () => overrideDialog.close());
byId("override-cancel").addEventListener("click", () => updateOverride(null));
byId("override-form").addEventListener("submit", (event) => {
    event.preventDefault();
    const duty = byId("override-duty").valueAsNumber;
    if (Number.isInteger(duty) && duty >= 0 && duty <= 100) updateOverride(duty);
});

async function refresh() {
    if (document.hidden || summaryPending) return;
    summaryPending = true;
    const generation = summaryGeneration;
    const connection = byId("connection");
    try {
        const response = await fetch("/api/clusters", { signal: AbortSignal.timeout(8000) });
        if (!response.ok) throw new Error("Telemetry unavailable");
        const snapshot = await response.json();
        if (generation !== summaryGeneration) return;
        fleet = snapshot.clusters;
        if (!fleet.some((cluster) => cluster.cluster_id === selected)) {
            selected = fleet[0]?.cluster_id ?? null;
            history = null;
        }
        renderFleet();
        renderCluster();
        connection.removeAttribute("data-error");
        if (connection.textContent) connection.textContent = "";
        await loadHistory();
    } catch {
        connection.setAttribute("data-error", "");
        const label = "Refresh failed · retrying";
        if (connection.textContent !== label) connection.textContent = label;
    } finally {
        summaryPending = false;
    }
}

byId("history-range").addEventListener("change", resetHistory);
if (typeof ResizeObserver === "function") {
    new ResizeObserver(drawChart).observe(canvas);
} else {
    window.addEventListener("resize", drawChart);
}
document.addEventListener("visibilitychange", refresh);
async function poll() {
    await refresh();
    window.setTimeout(poll, 3000);
}
poll();
