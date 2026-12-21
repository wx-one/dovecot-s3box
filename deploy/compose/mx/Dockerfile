# Postfix as the MX and for submission, delivering by LMTP to any Dovecot
# host. For trying out only.
FROM debian:13-slim
RUN apt-get update \
 && DEBIAN_FRONTEND=noninteractive apt-get install -y --no-install-recommends \
      postfix ca-certificates \
 && rm -rf /var/lib/apt/lists/*
COPY start.sh /start.sh
EXPOSE 25 587
CMD ["/bin/sh", "/start.sh"]
