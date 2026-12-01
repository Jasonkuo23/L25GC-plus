package fixture

// Vector is an encoded NGAP PDU with its independently expected stream class.
type Vector struct {
	Name string
	PDU  []byte
	UE   bool
}
