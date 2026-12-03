"""Shared parsing for authenticated admin and read-only proxy metrics."""
import re


def parse_metrics_lines(return_list, is_monitor):
    parsed_logs = []

    # --- MODE 1: CURRENT METRICS (PROMETHEUS FORMAT - NO CHARTS) ---
    if is_monitor:
        # Matches both 'metric{labels} val' AND 'metric val'
        promo_pattern = re.compile(r"^([a-zA-Z_:][a-zA-Z0-9_:]*)(?:\{(.*?)\})?\s+(.*)$")
        
        for line in return_list:
            line = line.strip()
            if not line or line.startswith('#'):
                continue
            
            match = promo_pattern.search(line)
            if match:
                parsed_logs.append({
                    'metric': match.group(1),
                    'labels': match.group(2) or '',
                    'value': match.group(3)
                })
            else:
                parsed_logs.append({'raw': line})

        return {
            'is_monitor': True,
            'logs': parsed_logs,
            'chart_labels': [],
            'charts_data': []
        }, None, 200

    # --- MODE 2: HISTORICAL LOGS (NAGIOS FORMAT - WITH CHARTS) ---
    timestamps = []
    history = []
    num_pattern = re.compile(r"([-+]?\d*\.\d+|\d+)")
    status_codes = {'OK': 0, 'WARNING': 1, 'CRITICAL': 2, 'UNKNOWN': 3}

    for line in return_list:
        line = line.replace('\n', '').strip()
        if not line:
            continue

        parts = line.split('|')
        main_part = parts[0].strip()
        perf_part = parts[1].strip() if len(parts) > 1 else ""

        try:
            main_split = [x.strip() for x in main_part.split(',', 2)]
            if len(main_split) >= 3:
                date_str, plugin, message = main_split[0], main_split[1], main_split[2]
            else:
                date_str, plugin, message = main_split[0], "Unknown", main_part

            known_statuses = ['OK', 'WARNING', 'CRITICAL', 'UNKNOWN']
            status = "UNKNOWN"
            clean_message = message.replace(':', ' ').replace('-', ' ').replace('.', ' ').replace(',', ' ')
            for word in clean_message.split():
                if word.upper() in known_statuses:
                    status = word.upper()
                    break
        except Exception:
            continue

        current_metrics = {}
        if perf_part:
            metrics = perf_part.split()
            for metric_str in metrics:
                if '=' in metric_str:
                    label, val_data = metric_str.split('=', 1)
                    label = label.replace("'", "").replace('"', "")
                    raw_val = val_data.split(';')[0]
                    match = num_pattern.search(raw_val)
                    if match:
                        current_metrics[label] = float(match.group(1))

        if not current_metrics:
            current_metrics['return_code'] = status_codes.get(status, 3)

        parsed_logs.append({
            'date': date_str,
            'plugin': plugin,
            'status': status,
            'message': message,
            'perf': perf_part
        })

        if current_metrics:
            date_parts = date_str.split(' ')
            time_label = date_parts[3] if len(date_parts) > 3 else date_str
            timestamps.append(time_label)
            history.append(current_metrics)

    timestamps.reverse()
    history.reverse()

    all_metric_names = set()
    for h in history:
        all_metric_names.update(h.keys())

    colors = ['#007bff', '#28a745', '#dc3545', '#ffc107', '#17a2b8', '#6610f2', '#e83e8c', '#fd7e14']
    charts_data = []

    for idx, metric_name in enumerate(sorted(all_metric_names)):
        data = [h.get(metric_name, None) for h in history]
        safe_id = re.sub(r'\W+', '_', metric_name)
        charts_data.append({
            'id': f"chart_{safe_id}",
            'title': metric_name,
            'data': data,
            'color': colors[idx % len(colors)]
        })

    return {
        'is_monitor': False,
        'logs': parsed_logs,
        'chart_labels': timestamps,
        'charts_data': charts_data
    }, None, 200
