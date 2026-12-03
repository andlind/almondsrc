"""Export Almond check results to an OTLP/HTTP collector."""

import logging
from threading import Lock

from opentelemetry._logs.severity import SeverityNumber
from opentelemetry.exporter.otlp.proto.http._log_exporter import OTLPLogExporter
from opentelemetry.exporter.otlp.proto.http.metric_exporter import OTLPMetricExporter
from opentelemetry.sdk._logs import LoggerProvider
from opentelemetry.sdk._logs.export import BatchLogRecordProcessor
from opentelemetry.sdk.metrics import MeterProvider
from opentelemetry.sdk.metrics.export import PeriodicExportingMetricReader
from opentelemetry.sdk.resources import Resource


logger = logging.getLogger(__name__)
_endpoint = "http://host.docker.internal:4318"
_pipeline = None
_lock = Lock()


class CollectorConnectionError(Exception):
    """Compatibility exception for existing HowRU callers."""


class _ExportPipeline:
    def __init__(self, endpoint):
        resource = Resource.create({"service.name": "almond-monitoring"})
        metric_exporter = OTLPMetricExporter(endpoint=endpoint + "/v1/metrics", timeout=5)
        reader = PeriodicExportingMetricReader(metric_exporter)
        self.meter_provider = MeterProvider(resource=resource, metric_readers=[reader])

        log_exporter = OTLPLogExporter(endpoint=endpoint + "/v1/logs")
        self.logger_provider = LoggerProvider(resource=resource)
        self.logger_provider.add_log_record_processor(BatchLogRecordProcessor(log_exporter))

        # Use local providers so endpoint changes do not replace global SDK providers.
        self.meter = self.meter_provider.get_meter("almond")
        self.log = self.logger_provider.get_logger("almond-logs")

    def shutdown(self):
        try:
            self.meter_provider.shutdown()
        finally:
            self.logger_provider.shutdown()


def set_otlp_endpoint(url):
    """Use a collector base URL for subsequent metrics and logs."""
    global _endpoint, _pipeline
    endpoint = url.strip().rstrip("/")
    with _lock:
        if endpoint == _endpoint:
            return
        _endpoint = endpoint
        previous_pipeline = _pipeline
        _pipeline = None

    # Let the old SDK providers finish queued exports to the previous endpoint.
    # The next batch can start on the new endpoint while they shut down.
    if previous_pipeline is not None:
        previous_pipeline.shutdown()


def clean_attributes(attrs):
    return {key: value for key, value in attrs.items() if value is not None}


def nagios_to_otel_severity(code):
    if code == 0:
        return SeverityNumber.INFO
    if code == 1:
        return SeverityNumber.WARN
    return SeverityNumber.ERROR


def _record_metrics(meter, metrics, host):
    for metric in metrics:
        name = metric["name"]
        unit = metric.get("unit", "")

        if "gauge" in metric:
            gauge = meter.create_gauge(name, unit=unit, description="Nagios gauge metric")
            for point in metric["gauge"]["dataPoints"]:
                attributes = clean_attributes(point["attributes"])
                # Status and output change between runs. Keep them in logs so
                # recovery records a new value for the same metric series.
                attributes.pop("plugin.output", None)
                attributes.pop("plugin.status", None)
                gauge.set(point["asDouble"], attributes={"host.name": host, **attributes})
        elif "histogram" in metric:
            histogram = meter.create_histogram(name, unit=unit, description="Nagios histogram metric")
            for point in metric["histogram"]["dataPoints"]:
                if "sum" not in point:
                    logger.warning("Nagios histogram %s is missing a sum", name)
                    continue
                attributes = clean_attributes(point["attributes"])
                histogram.record(point["sum"], attributes={"host.name": host, **attributes})
        else:
            logger.warning("Skipping unknown Nagios metric type for %s", name)


def export_otel_data(otel_objects):
    """Record each check's metrics and logs using the current collector."""
    global _pipeline
    with _lock:
        for obj in otel_objects:
            if _pipeline is None:
                # HowRU reads api.otlpEndpoint after importing this module.
                _pipeline = _ExportPipeline(_endpoint)

            _record_metrics(_pipeline.meter, obj["metrics"], obj["resource"]["host.name"])
            for log in obj.get("logs", []):
                attributes = log["attributes"]
                severity = nagios_to_otel_severity(attributes.get("plugin.status_code", 0))
                _pipeline.log.emit(
                    body=log["body"],
                    severity_text=log["severityText"],
                    severity_number=severity,
                    attributes=attributes,
                    timestamp=log["timeUnixNano"],
                )
