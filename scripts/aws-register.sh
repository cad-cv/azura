#!/bin/bash
# Make an AMI from the image of "make aws-image", in your own AWS account and
# with your own credentials: upload to S3, import as an EBS snapshot, register.
# Nothing else in this repository talks to AWS. Shows the plan and asks first.
# Usage: aws-register.sh image.img bucket [name]. AWS_REGION and AWS_PROFILE
# choose where. The bucket must exist in that region, and the role vmimport must
# be allowed to read it. YES=1 does not ask, KEEP=1 leaves the
# upload in the bucket.
set -euo pipefail
image=${1:?usage: aws-register.sh image.img bucket [name]} bucket=${2:?missing bucket}
name=${3:-azura-$(date -u +%Y%m%d-%H%M%S)}
[[ $name =~ ^[A-Za-z0-9().\ /@_-]{3,128}$ ]] || { echo "not a name for an AMI: $name" >&2; exit 1; }
command -v aws >/dev/null || { echo "Install the AWS CLI and configure it first" >&2; exit 1; }
export AWS_PAGER=
region=${AWS_REGION:-$(aws configure get region || true)}
[[ -n $region ]] || { echo "Set AWS_REGION" >&2; exit 1; }
export AWS_REGION=$region AWS_DEFAULT_REGION=$region

[[ $(dd if="$image" bs=1 skip=512 count=8 status=none) == 'EFI PART' ]] || { echo "$image has no GPT" >&2; exit 1; }
gib=$((($(stat -c %s "$image") + (1 << 30) - 1) >> 30))
echo "Account: $(aws sts get-caller-identity --query Account --output text), region $region"
echo "Plan: upload $image ($gib GiB) to s3://$bucket, import it as a snapshot, register it as \"$name\","
echo "      private to the account. S3 and the snapshot cost money until you delete them."
if [[ ${YES:-0} != 1 ]]; then
    read -rp 'Go on? [y/N] ' answer
    [[ $answer == [yY]* ]] || exit 1
fi

object=$name.img
object=${object// /_}
aws s3 cp --no-progress --sse AES256 "$image" "s3://$bucket/$object"
cleanup() {
    if [[ ${KEEP:-0} != 1 ]]; then aws s3 rm "s3://$bucket/$object"; fi
}
trap cleanup EXIT

task=$(aws ec2 import-snapshot --description "$name" --query ImportTaskId --output text \
    --disk-container "Description=$name,Format=RAW,UserBucket={S3Bucket=$bucket,S3Key=$object}")
echo "Import $task"
while :; do
    read -r status progress snapshot message < <(aws ec2 describe-import-snapshot-tasks --import-task-ids "$task" --output text \
        --query 'ImportSnapshotTasks[0].SnapshotTaskDetail.[Status,Progress,SnapshotId,StatusMessage]')
    echo "  $status ${progress/None/} ${message/None/}"
    case $status in
    completed) break ;;
    active) sleep 15 ;;
    *) echo "The import failed. Is there a role vmimport that may read s3://$bucket?" >&2; exit 1 ;;
    esac
done
aws ec2 wait snapshot-completed --snapshot-ids "$snapshot"

# Nitro shows every EBS volume as NVMe. The device name only marks the root.
ami=$(aws ec2 register-image --name "$name" --description "Azura" --architecture x86_64 \
    --virtualization-type hvm --boot-mode uefi --ena-support --imds-support v2.0 --root-device-name /dev/xvda \
    --block-device-mappings "DeviceName=/dev/xvda,Ebs={SnapshotId=$snapshot,VolumeType=gp3,DeleteOnTermination=true}" \
    --query ImageId --output text)
cat <<END
$ami from $snapshot in $region. Start one, for example:
  aws ec2 run-instances --region $region --image-id $ami --instance-type c7i.large \\
      --key-name YOUR-KEY --security-group-ids sg-YOURS \\
      --block-device-mappings 'DeviceName=/dev/xvda,Ebs={VolumeSize=20}'
  ssh root@ADDRESS
Remove it: aws ec2 deregister-image --image-id $ami; aws ec2 delete-snapshot --snapshot-id $snapshot
END
