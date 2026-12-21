#!/bin/sh
# Postfix for example.test, configured at start so the settings are in one
# place: what they do is in the comments.
set -eu

postconf -e \
  myhostname=mx.example.test \
  mydestination=localhost \
  mynetworks='127.0.0.0/8 [::1]/128' \
  maillog_file=/dev/stdout \
  smtputf8_enable=no \
  `# mail for example.test goes by LMTP to the Dovecot hosts: any will do,` \
  `# the name dovecot has the addresses of all of them` \
  virtual_mailbox_domains=example.test \
  virtual_transport=lmtp:inet:dovecot:24 \
  `# this setup sends nothing out: mail for other domains bounces` \
  default_transport='error:this demo does not send mail out' \
  relay_transport='error:this demo does not send mail out' \
  `# logins for submission are checked by Dovecot` \
  smtpd_sasl_type=dovecot \
  smtpd_sasl_path=inet:dovecot:12345

# submission on 587: only for users who logged in (no TLS here, demo only)
postconf -M submission/inet='submission inet n - n - - smtpd'
postconf -P \
  submission/inet/syslog_name=postfix/submission \
  submission/inet/smtpd_sasl_auth_enable=yes \
  submission/inet/smtpd_recipient_restrictions=permit_sasl_authenticated,reject \
  submission/inet/smtpd_relay_restrictions=permit_sasl_authenticated,reject

# no chroot: Docker's resolver has to be reachable for the names above
postconf -F '*/*/chroot = n'

exec postfix start-fg
