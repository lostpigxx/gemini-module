//! Logging and optional OpenTelemetry (OTLP/HTTP) distributed tracing initialization (`--features otel`).

use anyhow::Result;
use tracing_subscriber::layer::SubscriberExt;
use tracing_subscriber::util::SubscriberInitExt;
use tracing_subscriber::EnvFilter;

#[cfg(feature = "otel")]
use opentelemetry::trace::TracerProvider as _;

pub struct TelemetryGuard {
    #[cfg(feature = "otel")]
    provider: Option<opentelemetry_sdk::trace::SdkTracerProvider>,
}

impl TelemetryGuard {
    pub fn shutdown(self) {
        #[cfg(feature = "otel")]
        if let Some(provider) = self.provider {
            let _ = provider.shutdown();
        }
    }
}

pub fn init_telemetry(
    level: &str,
    json: bool,
    service_name: &str,
    otlp_endpoint: Option<&str>,
) -> Result<TelemetryGuard> {
    let upper = level.to_uppercase();
    let normalized = match upper.as_str() {
        "WARNING" => "warn",
        "CRITICAL" => "error",
        other => other,
    };
    let filter = EnvFilter::try_from_default_env()
        .unwrap_or_else(|_| EnvFilter::new(format!("gemini_crdt_syncer={normalized},warn")));

    #[cfg(feature = "otel")]
    {
        if let Some(endpoint) = otlp_endpoint {
            use opentelemetry_otlp::WithExportConfig;
            use opentelemetry_sdk::Resource;

            let exporter = opentelemetry_otlp::SpanExporter::builder()
                .with_http()
                .with_endpoint(endpoint)
                .build()?;
            let resource = Resource::builder()
                .with_service_name(service_name.to_string())
                .build();
            let provider = opentelemetry_sdk::trace::SdkTracerProvider::builder()
                .with_resource(resource)
                .with_batch_exporter(exporter)
                .build();
            let tracer = provider.tracer("gemini-crdt-syncer");
            let otel_layer = tracing_opentelemetry::layer().with_tracer(tracer);

            if json {
                tracing_subscriber::registry()
                    .with(filter)
                    .with(otel_layer)
                    .with(tracing_subscriber::fmt::layer().json())
                    .init();
            } else {
                tracing_subscriber::registry()
                    .with(filter)
                    .with(otel_layer)
                    .with(tracing_subscriber::fmt::layer().with_target(false))
                    .init();
            }
            return Ok(TelemetryGuard {
                provider: Some(provider),
            });
        }
    }

    #[cfg(not(feature = "otel"))]
    {
        let _ = service_name;
        if let Some(ep) = otlp_endpoint {
            anyhow::bail!(
                "--otlp-endpoint {ep} requires compiling gemini-crdt-syncer with `--features otel`"
            );
        }
    }

    if json {
        tracing_subscriber::registry()
            .with(filter)
            .with(tracing_subscriber::fmt::layer().json())
            .init();
    } else {
        tracing_subscriber::registry()
            .with(filter)
            .with(tracing_subscriber::fmt::layer().with_target(false))
            .init();
    }

    Ok(TelemetryGuard {
        #[cfg(feature = "otel")]
        provider: None,
    })
}
