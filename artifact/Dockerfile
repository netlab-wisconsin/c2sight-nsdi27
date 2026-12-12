FROM python:3.12-slim
WORKDIR /opt/c2sight
COPY artifact/requirements.lock artifact/
RUN python -m pip install --no-cache-dir -r artifact/requirements.lock
COPY . .
ENV PYTHONDONTWRITEBYTECODE=1 MPLBACKEND=Agg HOME=/tmp
USER 65534:65534
ENTRYPOINT ["python", "artifact/run.py"]
CMD ["smoke", "--output", "/tmp/c2sight"]
