# Multi-stage image for the chromatic calibration library-swap diagnostic API.
# The ELF sample and BOTH same-named library versions are compiled inside the
# image from the sources in native/ and delivered at /opt/cal-diagnostic.

# ---------- build stage: self-delivered ELF sample + two lib versions ------
FROM gcc:12-bookworm AS builder
WORKDIR /src
COPY native/ /src/native/
RUN bash /src/native/build.sh

# ---------- runtime stage: stdlib-only Python diagnostic API ---------------
FROM python:3.11-slim-bookworm AS runtime

ENV PYTHONUNBUFFERED=1 \
    PYTHONDONTWRITEBYTECODE=1 \
    CAL_SAMPLE_ROOT=/opt/cal-diagnostic \
    HOST=0.0.0.0 \
    LISTEN_PORTS=8080,8000

WORKDIR /app

# Diagnostic API (Python standard library only - no pip dependencies).
COPY service/ /app/service/

# Delivered ELF sample layout:
#   /opt/cal-diagnostic/bin/cal_sample
#   /opt/cal-diagnostic/bin/cal_trial
#   /opt/cal-diagnostic/libs/old/libcal.so   (Build ID A, calibration 101)
#   /opt/cal-diagnostic/libs/new/libcal.so    (Build ID B, calibration 102)
COPY --from=builder /src/native/dist /opt/cal-diagnostic

EXPOSE 8080 8000

HEALTHCHECK --interval=10s --timeout=5s --start-period=20s --retries=6 \
    CMD python3 -c "import urllib.request; urllib.request.urlopen('http://127.0.0.1:8080/health', timeout=5).read()"

CMD ["python3", "/app/service/app.py"]
